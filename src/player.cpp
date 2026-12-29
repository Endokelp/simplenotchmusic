// Finds songs with yt-dlp, plays them with MediaPlayer, loads covers and reads the audio meters.
#include "notch.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Media.Core.h>
#include <winrt/Windows.Media.Playback.h>
#include <winrt/Windows.Security.Cryptography.h>
#include <winrt/Windows.Security.Cryptography.Core.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Filters.h>
#include <winrt/Windows.Web.Http.Headers.h>

#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <mutex>
#include <thread>

using winrt::Windows::Foundation::Uri;
using winrt::Windows::Media::Core::MediaSource;
using winrt::Windows::Storage::StorageFile;
using winrt::Windows::Storage::Streams::IBuffer;
using winrt::Windows::Web::Http::HttpClient;
using namespace winrt::Windows::Media::Playback;

namespace fs = std::filesystem;

namespace notch {

struct Lookup {
    winrt::handle job;  // closing it kills yt-dlp, even if this process dies first
    std::atomic<bool> cancelled{false};
};

namespace {

std::atomic<int> g_threads{0};
std::mutex g_spawn, g_tool;

template <class Work>
void Background(Work work) {
    ++g_threads;
    std::thread([work = std::move(work)] {
        winrt::init_apartment();
        work();
        winrt::uninit_apartment();
        --g_threads;
    }).detach();
}

HttpClient Client() {
    winrt::Windows::Web::Http::Filters::HttpBaseProtocolFilter filter;
    // Otherwise the system web cache keeps a second copy of a 23 MB download.
    filter.CacheControl().WriteBehavior(winrt::Windows::Web::Http::Filters::HttpCacheWriteBehavior::NoCache);
    HttpClient client(filter);
    client.DefaultRequestHeaders().UserAgent().ParseAdd(L"SimpleNotchMusic");
    return client;
}

// Downloads yt-dlp.exe from its official release and refuses it unless it matches the published SHA-256.
bool EnsureTool(HWND window, WPARAM ticket, const fs::path& data) {
    using namespace winrt::Windows::Security::Cryptography;
    using namespace winrt::Windows::Storage::Streams;

    const fs::path tool = data / L"yt-dlp.exe", part = data / L"yt-dlp.exe.part";
    std::error_code error;
    if (fs::exists(tool, error)) return true;
    PostMessageW(window, WM_NOTCH_SETUP, ticket, 0);
    const std::lock_guard lock(g_tool);
    if (fs::exists(tool, error)) return true;

    try {
        const HttpClient client = Client();
        const std::wstring release = L"https://github.com/yt-dlp/yt-dlp/releases/latest/download/";
        // shortcut: a release published between these two requests fails the check; the next request tries again.
        const std::string expected = ChecksumFor(winrt::to_string(client.GetStringAsync(Uri(release + L"SHA2-256SUMS")).get()), "yt-dlp.exe");
        if (expected.empty()) return false;

        const auto response = client.GetAsync(Uri(release + L"yt-dlp.exe"), winrt::Windows::Web::Http::HttpCompletionOption::ResponseHeadersRead).get();
        response.EnsureSuccessStatusCode();
        const auto stream = response.Content().ReadAsInputStreamAsync().get();
        const auto hash = Core::HashAlgorithmProvider::OpenAlgorithm(Core::HashAlgorithmNames::Sha256()).CreateHash();
        winrt::file_handle file{CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
        if (!file) return false;
        Buffer buffer(64 * 1024);
        for (;;) {
            const IBuffer chunk = stream.ReadAsync(buffer, buffer.Capacity(), InputStreamOptions::Partial).get();
            if (!chunk.Length()) break;
            DWORD written = 0;
            if (!WriteFile(file.get(), chunk.data(), chunk.Length(), &written, nullptr) || written != chunk.Length()) return false;
            hash.Append(chunk);
        }
        file.close();
        if (winrt::to_string(CryptographicBuffer::EncodeToHexString(hash.GetValueAndReset())) != expected) {
            fs::remove(part, error);
            return false;
        }
        return MoveFileExW(part.c_str(), tool.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    } catch (const winrt::hresult_error&) {
        return false;
    }
}

std::wstring Quote(const std::wstring& path) { return L"\"" + path + L"\""; }  // Windows paths cannot hold quotes

std::wstring SongSearchUrl(std::wstring_view query) {
    return L"https://music.youtube.com/search?q=" + FromUtf8(EncodeQuery(query)) + L"#songs";
}

// Runs yt-dlp inside the lookup's job, hands over each line it prints and returns its exit code.
template <class OnLine>
DWORD Run(const Lookup& lookup, const fs::path& tool, const std::wstring& arguments, const fs::path& temp, OnLine on_line) {
    winrt::handle output, process;
    {
        // One spawn at a time: TEMP is set for the child, and no other child may inherit this pipe.
        const std::lock_guard lock(g_spawn);
        SetEnvironmentVariableW(L"TEMP", temp.c_str());
        SetEnvironmentVariableW(L"TMP", temp.c_str());

        SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
        HANDLE read = nullptr, write = nullptr;
        if (!CreatePipe(&read, &write, &inherit, 0)) return 1;
        output.attach(read);
        const winrt::handle write_end{write};
        SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
        const winrt::file_handle null{CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr)};

        STARTUPINFOW startup{sizeof startup};
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = startup.hStdError = null.get();
        startup.hStdOutput = write;
        std::wstring command = Quote(tool.wstring()) + L" " + arguments;
        PROCESS_INFORMATION info{};
        if (!CreateProcessW(tool.c_str(), command.data(), nullptr, nullptr, TRUE,
                            CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | CREATE_SUSPENDED, nullptr, nullptr, &startup, &info))
            return 1;
        process.attach(info.hProcess);
        const winrt::handle thread{info.hThread};
        if (!AssignProcessToJobObject(lookup.job.get(), process.get()) || lookup.cancelled) TerminateProcess(process.get(), 1);
        ResumeThread(thread.get());
    }

    std::string pending;
    char chunk[512];
    DWORD got = 0;
    while (ReadFile(output.get(), chunk, sizeof chunk, &got, nullptr) && got) {
        pending.append(chunk, got);
        for (size_t end; (end = pending.find('\n')) != std::string::npos; pending.erase(0, end + 1))
            on_line(std::string_view(pending).substr(0, end));
    }
    WaitForSingleObject(process.get(), INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process.get(), &code);
    return code;
}

// The files of a process that was just killed can stay locked for a moment.
void RemoveFolder(const fs::path& folder) {
    std::error_code error;
    for (int attempt = 0; attempt < 20; ++attempt) {
        fs::remove_all(folder, error);
        if (!error) return;
        Sleep(50);
    }
}

// `source` is the end of the command line: what to search or play.
void Work(const Lookup& lookup, HWND window, WPARAM ticket, const fs::path& data, const std::wstring& source, bool search) {
    const fs::path tool = data / L"yt-dlp.exe", cache = data / L"cache";
    const fs::path folder = cache / std::to_wstring(ticket), download = folder / L"song.aac";
    std::wstring output = download.wstring();
    for (size_t at = 0; (at = output.find(L'%', at)) != std::wstring::npos; at += 2) output.insert(at, 1, L'%');  // -o is a template

    const std::wstring arguments =
        L"--ignore-config --no-warnings --fixup never --encoding utf-8 --no-progress -q --no-js-runtimes --cache-dir " +
        Quote((cache / L"yt").wstring()) +
        L" --extractor-args youtube:player_client=visionos -f 234 -N 8 --match-filters \"duration<1200\" --max-downloads 1"
        L" --force-overwrites --no-simulate --print \"before_dl:%(id)s\t%(title)s\t%(artist,channel)s\" -o " +
        Quote(output) + source;

    Found found;
    std::error_code error;
    if (EnsureTool(window, ticket, data)) {
        for (int attempt = 0; attempt < 2 && !lookup.cancelled; ++attempt) {
            fs::create_directories(folder, error);
            bool titled = false;
            const DWORD code = Run(lookup, tool, arguments, folder, [&](std::string_view line) {
                Track track;
                if (!ParseTrack(line, track)) return;
                titled = true;
                found.track = track;
                Post(window, WM_NOTCH_TRACK, ticket, std::move(track));
            });
            if (lookup.cancelled) break;

            // yt-dlp exits with 101 when it stops at --max-downloads.
            const auto bytes = fs::file_size(download, error);
            if (titled && (code == 0 || code == 101) && !error && bytes > 0) {
                found.file = cache / (std::to_wstring(ticket) + L".aac");
                fs::rename(download, found.file, error);
                if (!error) {
                    found.status = Status::Ok;
                    // The radio skips what is listed here, its seed included, and a queued song can become the seed.
                    // A search starts the list over.
                    std::ofstream(cache / L"played.txt", std::ios::binary | (search ? std::ios::trunc : std::ios::app))
                        << "youtube " << found.track.id << '\n';
                }
                break;
            }
            if (code == 0 && !titled) {
                found.status = Status::Nothing;
                break;
            }
            if (attempt == 0) {  // YouTube changes under us now and then; a newer yt-dlp is the usual fix.
                Run(lookup, tool, L"--ignore-config -U", folder, [](std::string_view) {});
                fs::remove(data / L"yt-dlp.exe.old", error);
            }
        }
        RemoveFolder(folder);
    }
    if (lookup.cancelled) {
        fs::remove(found.file, error);
        return;
    }
    Post(window, WM_NOTCH_FOUND, ticket, std::move(found));
}

std::shared_ptr<Lookup> NewLookup() {
    auto lookup = std::make_shared<Lookup>();
    lookup->job.attach(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(lookup->job.get(), JobObjectExtendedLimitInformation, &limits, sizeof limits);
    return lookup;
}

std::shared_ptr<Lookup> Start(HWND window, WPARAM ticket, const fs::path& data, std::wstring source, bool search) {
    auto lookup = NewLookup();
    Background([=, source = std::move(source)] { Work(*lookup, window, ticket, data, source, search); });
    return lookup;
}

// Centre-cropped to a square at the largest size the pill shows it: 48 DIP at 200%.
std::shared_ptr<const Cover> Decode(const IBuffer& image) {
    constexpr UINT side = 96;
    winrt::com_ptr<IWICImagingFactory> factory;
    winrt::com_ptr<IWICStream> stream;
    winrt::com_ptr<IWICBitmapDecoder> decoder;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    winrt::com_ptr<IWICFormatConverter> converter;
    winrt::com_ptr<IWICBitmapClipper> clipper;
    winrt::com_ptr<IWICBitmapScaler> scaler;
    winrt::check_hresult(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.put())));
    winrt::check_hresult(factory->CreateStream(stream.put()));
    winrt::check_hresult(stream->InitializeFromMemory(image.data(), image.Length()));
    winrt::check_hresult(factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder.put()));
    winrt::check_hresult(decoder->GetFrame(0, frame.put()));
    winrt::check_hresult(factory->CreateFormatConverter(converter.put()));
    winrt::check_hresult(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom));
    UINT width = 0, height = 0;
    winrt::check_hresult(converter->GetSize(&width, &height));
    const UINT edge = std::min(width, height);
    const WICRect square{static_cast<INT>((width - edge) / 2), static_cast<INT>((height - edge) / 2), static_cast<INT>(edge), static_cast<INT>(edge)};
    winrt::check_hresult(factory->CreateBitmapClipper(clipper.put()));
    winrt::check_hresult(clipper->Initialize(converter.get(), &square));
    winrt::check_hresult(factory->CreateBitmapScaler(scaler.put()));
    winrt::check_hresult(scaler->Initialize(clipper.get(), side, side, WICBitmapInterpolationModeFant));

    auto cover = std::make_shared<Cover>();
    cover->size = side;
    cover->pixels.resize(side * side);
    winrt::check_hresult(scaler->CopyPixels(nullptr, side * 4, side * side * 4, reinterpret_cast<BYTE*>(cover->pixels.data())));
    cover->accent = Accent(cover->pixels);
    return cover;
}

std::wstring CoverUrl(const std::string& id) { return L"https://i.ytimg.com/vi/" + FromUtf8(id) + L"/mqdefault.jpg"; }

}  // namespace

std::shared_ptr<Lookup> StartSearch(HWND window, WPARAM ticket, const fs::path& data, const std::wstring& query) {
    return Start(window, ticket, data, L" --playlist-items 1:5 " + Quote(SongSearchUrl(query)), true);
}

std::shared_ptr<Lookup> StartTrack(HWND window, WPARAM ticket, const fs::path& data, const Track& track) {
    // The id has already passed ParseTrack at the catalog boundary.
    return Start(window, ticket, data, L" --no-playlist " + Quote(L"https://music.youtube.com/watch?v=" + FromUtf8(track.id)), false);
}

std::shared_ptr<Lookup> StartMatch(HWND window, WPARAM ticket, const fs::path& data, const std::wstring& query) {
    auto lookup = NewLookup();
    Background([=] {
        const fs::path cache = data / L"cache", folder = cache / std::to_wstring(ticket);
        Found match;
        if (EnsureTool(window, ticket, data) && !lookup->cancelled) {
            std::error_code error;
            fs::create_directories(folder, error);
            const std::wstring arguments = L"--ignore-config --no-warnings --encoding utf-8 --flat-playlist --skip-download"
                L" --playlist-items 1 --socket-timeout 8 --retries 0 --cache-dir " + Quote((cache / L"yt").wstring()) +
                L" --print \"%(id)s\t%(title)s\t%(artist,channel,uploader)s\" " + Quote(SongSearchUrl(query));
            const DWORD code = Run(*lookup, data / L"yt-dlp.exe", arguments, folder, [&](std::string_view line) {
                if (ParseTrack(line, match.track)) match.status = Status::Ok;
            });
            if (code == 0 && match.status != Status::Ok) match.status = Status::Nothing;
            RemoveFolder(folder);
        }
        if (!lookup->cancelled) Post(window, WM_NOTCH_MATCH, ticket, std::move(match));
    });
    return lookup;
}

std::shared_ptr<Lookup> StartRadio(HWND window, WPARAM ticket, const fs::path& data, const std::string& seed) {
    const std::wstring id = FromUtf8(seed);
    // shortcut: the radio ends after the 50 songs of the seed's mix; reseed from the last song if that ever matters.
    return Start(window, ticket, data,
                 L" --download-archive " + Quote((data / L"cache" / L"played.txt").wstring()) +
                     L" --playlist-items 1:50 \"https://music.youtube.com/watch?v=" + id + L"&list=RDAMVM" + id + L"\"",
                 false);
}

void Cancel(std::shared_ptr<Lookup>& lookup) {
    if (!lookup) return;
    lookup->cancelled = true;
    TerminateJobObject(lookup->job.get(), 1);
    lookup.reset();
}

void StartSetup(HWND window, WPARAM ticket, const fs::path& data) {
    Background([=] {
        const BOOL ready = EnsureTool(window, ticket, data);
        // A new yt-dlp.exe takes seconds to start the first time (unpacking, virus scan). Pay that before the first song.
        if (ready) Run(*NewLookup(), data / L"yt-dlp.exe", L"--ignore-config --version", data / L"cache", [](std::string_view) {});
        PostMessageW(window, WM_NOTCH_READY, ticket, ready);
    });
}

void WaitForLookups() {
    for (const ULONGLONG start = GetTickCount64(); g_threads > 0 && GetTickCount64() - start < 3000;) Sleep(20);
}

void StartCover(HWND window, const std::string& id) {
    Background([=] {
        std::shared_ptr<const Cover> cover;
        try {
            cover = Decode(Client().GetBufferAsync(Uri(CoverUrl(id))).get());
        } catch (const winrt::hresult_error&) {  // a missing cover never holds up the song
        }
        Post(window, WM_NOTCH_COVER, 0, CoverArrival{id, std::move(cover)});
    });
}

namespace audio {
namespace {

MediaPlayer g_player{nullptr};
MediaSource g_source{nullptr};
HWND g_window = nullptr;
bool g_muted = false, g_quiet = false;
std::atomic<unsigned> g_serial{0};
std::atomic<bool> g_starting{false};  // told to play and not there yet; the session reads Paused on the way

void Report(AudioEvent event) { PostMessageW(g_window, WM_NOTCH_AUDIO, g_serial, static_cast<LPARAM>(event)); }

double Volume() { return g_quiet ? 0.15 : 1.0; }

// Created on the first song, so an idle pill never loads the media stack.
void Create() {
    if (g_player) return;
    g_player = MediaPlayer();
    g_player.AutoPlay(false);
    g_player.AudioCategory(MediaPlayerAudioCategory::Media);
    g_player.IsMuted(g_muted);
    g_player.Volume(Volume());
    const auto keys = g_player.CommandManager();
    keys.NextBehavior().EnablingRule(MediaCommandEnablingRule::Always);
    const auto pass = [](AudioEvent event) {
        return [event](auto&&, const auto& args) {
            args.Handled(true);
            Report(event);
        };
    };
    keys.PlayReceived(pass(AudioEvent::PlayKey));
    keys.PauseReceived(pass(AudioEvent::PauseKey));
    keys.NextReceived(pass(AudioEvent::NextKey));
    g_player.MediaEnded([](auto&&, auto&&) { Report(AudioEvent::Ended); });
    g_player.MediaFailed([](auto&&, auto&&) { Report(AudioEvent::Failed); });
    g_player.PlaybackSession().PlaybackStateChanged([](const MediaPlaybackSession& session, auto&&) {
        if (session.PlaybackState() != MediaPlaybackState::Playing) return;
        g_starting = false;
        Report(AudioEvent::Started);
    });
}

}  // namespace

void Init(HWND window, bool muted) {
    g_window = window;
    g_muted = muted;
}

void Play(const fs::path& file, const Track& track, bool paused) {
    Create();
    try {
        const MediaSource source = MediaSource::CreateFromStorageFile(StorageFile::GetFileFromPathAsync(file.c_str()).get());
        const MediaPlaybackItem item(source);
        auto shown = item.GetDisplayProperties();  // for the media keys and the Windows media flyout
        shown.Type(winrt::Windows::Media::MediaPlaybackType::Music);
        shown.MusicProperties().Title(track.title);
        shown.MusicProperties().Artist(track.artist);
        shown.Thumbnail(winrt::Windows::Storage::Streams::RandomAccessStreamReference::CreateFromUri(Uri(CoverUrl(track.id))));
        item.ApplyDisplayProperties(shown);

        const MediaSource previous = std::exchange(g_source, source);
        ++g_serial;  // only now: until here an event is still about the old song
        g_player.Source(item);
        g_starting = !paused;
        if (paused) g_player.Pause();
        else g_player.Play();
        if (previous) previous.Close();  // lets go of the old file so it can be deleted
    } catch (const winrt::hresult_error&) {
        Report(AudioEvent::Failed);
    }
}

void Pause() {
    g_starting = false;
    if (g_player) g_player.Pause();
}

void Resume() {
    if (!g_player) return;
    g_starting = g_player.PlaybackSession().PlaybackState() != MediaPlaybackState::Playing;  // no change, no event
    g_player.Play();
}

void SeekTo(float seconds) {
    if (!g_player) return;
    const auto session = g_player.PlaybackSession();
    if (!session.CanSeek()) return;
    const auto position = std::chrono::duration_cast<winrt::Windows::Foundation::TimeSpan>(std::chrono::duration<float>(seconds));
    session.Position(std::clamp(position, decltype(position){}, session.NaturalDuration()));
}

void Seek(int seconds) { SeekTo(Now().position + seconds); }

Time Now() {
    if (!g_player) return {};
    const auto session = g_player.PlaybackSession();
    const auto seconds = [](winrt::Windows::Foundation::TimeSpan span) { return std::chrono::duration<float>(span).count(); };
    return {seconds(session.Position()), seconds(session.NaturalDuration())};
}

void Restart() {
    if (g_player && g_player.PlaybackSession().CanSeek()) g_player.PlaybackSession().Position({});
}

void Close() {
    ++g_serial;
    if (g_player) g_player.Close();
    if (g_source) g_source.Close();
    g_player = nullptr;
    g_source = nullptr;
}

void Duck(bool quiet) {
    g_quiet = quiet;
    if (g_player) g_player.Volume(Volume());
}

bool Playing() {
    if (!g_player) return false;
    if (g_starting) return true;
    const auto state = g_player.PlaybackSession().PlaybackState();
    return state == MediaPlaybackState::Opening || state == MediaPlaybackState::Buffering || state == MediaPlaybackState::Playing;
}

unsigned Serial() { return g_serial; }

}  // namespace audio

namespace {
winrt::com_ptr<IAudioMeterInformation> g_meter[2];
}

float Level(bool microphone) {
    auto& meter = g_meter[microphone];
    if (!meter) {
        winrt::com_ptr<IMMDeviceEnumerator> devices;
        winrt::com_ptr<IMMDevice> device;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(devices.put()))) &&
            SUCCEEDED(devices->GetDefaultAudioEndpoint(microphone ? eCapture : eRender, eConsole, device.put())))
            device->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr, meter.put_void());
    }
    float peak = 0;
    if (meter && FAILED(meter->GetPeakValue(&peak))) meter = nullptr;
    return peak;
}

// Dropped whenever the pill hides, so a change of headphones is picked up.
void ReleaseMeters() {
    g_meter[0] = nullptr;
    g_meter[1] = nullptr;
}

}  // namespace notch
