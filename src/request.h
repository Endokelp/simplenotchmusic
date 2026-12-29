// Pure text handling: what the user asked for, and what yt-dlp and GitHub hand back.
#pragma once

#include <windows.h>

#include <string>
#include <string_view>
#include <regex>
#include <vector>

namespace notch {

enum class Command { Nothing, Search, Pause, Resume, Next, Rewind, Forward, Restart, Quit };

struct Request {
    Command command = Command::Nothing;
    std::wstring query;  // set for Search
    std::vector<std::wstring> following;
};

struct Track {
    std::string id;
    std::wstring title, artist;
};

inline std::string ToUtf8(std::wstring_view text) {
    std::string out(WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), static_cast<int>(out.size()), nullptr, nullptr);
    return out;
}

inline std::wstring FromUtf8(std::string_view text) {
    std::wstring out(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), static_cast<int>(out.size()));
    return out;
}

// Trims spaces and the punctuation that speech recognition likes to add at the end.
inline std::wstring Tidy(std::wstring_view text) {
    constexpr std::wstring_view space = L" \t\r\n\x00a0";
    constexpr std::wstring_view tail = L" \t\r\n\x00a0.,!?;:\x2026\x0964\x3002\xff01\xff1f";
    const size_t first = text.find_first_not_of(space);
    const size_t last = text.find_last_not_of(tail);
    if (first == std::wstring_view::npos || last == std::wstring_view::npos || last < first) return {};
    return std::wstring(text.substr(first, last - first + 1));
}

inline Request ParseRequest(std::wstring_view input) {
    std::wstring text = Tidy(input);
    if (text.empty()) return {};
    std::wstring lower = text;
    CharLowerBuffW(lower.data(), static_cast<DWORD>(lower.size()));

    static constexpr struct { std::wstring_view said; Command command; } exact[] = {
        {L"pause", Command::Pause},   {L"stop", Command::Pause},  {L"resume", Command::Resume},
        {L"continue", Command::Resume}, {L"play", Command::Resume}, {L"next", Command::Next},
        {L"skip", Command::Next},     {L"next song", Command::Next},
        {L"rewind", Command::Rewind}, {L"back 10 seconds", Command::Rewind}, {L"rewind 10 seconds", Command::Rewind},
        {L"forward", Command::Forward}, {L"forward 10 seconds", Command::Forward},
        {L"restart", Command::Restart}, {L"start over", Command::Restart},
        {L"quit", Command::Quit},     {L"exit", Command::Quit},
    };
    for (const auto& entry : exact)
        if (lower == entry.said) return {entry.command, {}};

    constexpr std::wstring_view separators = L" ,\t\r\n";
    const auto drop_front = [&](size_t count) {
        const size_t content = lower.find_first_not_of(separators, count);
        count = content == std::wstring::npos ? lower.size() : content;
        text.erase(0, count);
        lower.erase(0, count);
    };
    const auto strip_lead = [&](std::initializer_list<std::wstring_view> phrases) {
        for (std::wstring_view phrase : phrases) {
            const size_t n = phrase.size();
            if (lower.compare(0, n, phrase) == 0 && (lower.size() == n || separators.find(lower[n]) != separators.npos)) {
                drop_front(n);
                return true;
            }
        }
        return false;
    };
    // Politeness only counts around a request to play: "Hey Jude" and "Please Please Please" are songs.
    const std::wstring whole = text;
    strip_lead({L"can you", L"could you", L"please", L"hey"});
    const bool asked_to_play = strip_lead({L"play", L"put on", L"i want to hear", L"i want to listen to"});
    if (asked_to_play) {
        for (std::wstring_view phrase : {std::wstring_view(L" please"), std::wstring_view(L" for me")}) {
            if (lower.size() > phrase.size() && lower.compare(lower.size() - phrase.size(), phrase.size(), phrase) == 0) {
                text = Tidy(std::wstring_view(text).substr(0, text.size() - phrase.size()));
                break;
            }
        }
    } else {
        text = whole;
    }

    if (text.empty()) return {Command::Resume, {}};

    // An unadorned title can contain "then". Spoken connectors apply after a play request;
    // pasted lists can use one song per line or semicolons.
    static const std::wregex lines(LR"([;\r\n]+)");
    static const std::wregex sequence(
        LR"([;\r\n]+|[,.]?[ \t]+(?:and[ \t]+)?(?:then[ \t]+)?(?:end|finish)(?:[ \t]+it)?[ \t]+with[ \t]+|[,.]?[ \t]+(?:and[ \t]+)?then(?![ \t]+by\b)[ \t]+)",
        std::regex_constants::icase);
    Request request{Command::Search, {}};
    size_t start = 0;
    const auto add = [&](size_t end) {
        const std::wstring_view part = std::wstring_view(text).substr(start, end - start);
        const size_t first = part.find_first_not_of(L", \t\r\n");
        if (first == part.npos) return;
        std::wstring song = Tidy(part.substr(first));
        if (song.empty()) return;
        if (request.query.empty()) request.query = std::move(song);
        else request.following.push_back(std::move(song));
    };
    for (auto match = std::wsregex_iterator(text.begin(), text.end(), asked_to_play ? sequence : lines);
         match != std::wsregex_iterator(); ++match) {
        const size_t at = static_cast<size_t>(match->position());
        add(at);
        start = at + match->length();
    }
    add(text.size());
    return request.query.empty() ? Request{} : request;
}

// Everything except RFC 3986 unreserved characters is escaped, which also makes the result
// safe to place on a command line.
inline std::string EncodeQuery(std::wstring_view query) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : ToUtf8(query)) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

// "Arijit Singh, Mithoon, Mithoon" reads as "Arijit Singh, Mithoon".
inline std::wstring UniqueArtists(const std::wstring& names) {
    std::wstring out;
    for (size_t start = 0; start < names.size();) {
        size_t end = names.find(L", ", start);
        if (end == std::wstring::npos) end = names.size();
        const std::wstring name = names.substr(start, end - start);
        if ((L", " + out + L", ").find(L", " + name + L", ") == std::wstring::npos)
            out += out.empty() ? name : L", " + name;
        start = end + 2;
    }
    return out;
}

// One "<id>\t<title>\t<artist>" line of UTF-8 from yt-dlp. The id goes back onto a command
// line and into a URL, so anything outside YouTube's alphabet is rejected.
inline bool ParseTrack(std::string_view line, Track& track) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    const size_t first = line.find('\t');
    if (first == std::string_view::npos) return false;
    const size_t second = line.find('\t', first + 1);
    if (second == std::string_view::npos) return false;

    const std::string_view id = line.substr(0, first);
    if (id.empty() || id.size() > 64) return false;
    for (const char c : id)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;

    const std::wstring artist = FromUtf8(line.substr(second + 1));
    track.id = id;
    track.title = FromUtf8(line.substr(first + 1, second - first - 1));
    track.artist = artist == L"NA" ? std::wstring() : UniqueArtists(artist);
    return !track.title.empty();
}

// The lower-case SHA-256 listed for `name` in a SHA2-256SUMS file, or "" if there is none.
inline std::string ChecksumFor(std::string_view sums, std::string_view name) {
    while (!sums.empty()) {
        const size_t end = sums.find('\n');
        std::string_view line = sums.substr(0, end);
        sums.remove_prefix(end == std::string_view::npos ? sums.size() : end + 1);
        while (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.size() == 66 + name.size() && line.substr(64, 2) == "  " && line.substr(66) == name)
            return std::string(line.substr(0, 64));
    }
    return {};
}

}  // namespace notch
