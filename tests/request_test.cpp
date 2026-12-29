#undef NDEBUG
#include <cassert>
#include <cstdio>

#include "../src/request.h"

using namespace notch;

static void Expect(const wchar_t* said, Command command, const wchar_t* query = L"") {
    const Request request = ParseRequest(said);
    if (request.command != command || request.query != query || !request.following.empty()) {
        wprintf(L"\"%s\" gave command %d, query \"%s\"\n", said, static_cast<int>(request.command), request.query.c_str());
        assert(false);
    }
}

int main() {
    Expect(L"pause", Command::Pause);
    Expect(L"  Stop. ", Command::Pause);
    Expect(L"Resume", Command::Resume);
    Expect(L"continue!", Command::Resume);
    Expect(L"Play.", Command::Resume);
    Expect(L"next", Command::Next);
    Expect(L"SKIP", Command::Next);
    Expect(L"Next song?", Command::Next);
    Expect(L"Rewind.", Command::Rewind);
    Expect(L"Forward 10 seconds", Command::Forward);
    Expect(L"Start over", Command::Restart);
    Expect(L"quit", Command::Quit);
    Expect(L"Exit", Command::Quit);
    Expect(L"", Command::Nothing);
    Expect(L" ... ", Command::Nothing);
    Expect(L"can you play", Command::Resume);

    Expect(L"Tum Hi Ho", Command::Search, L"Tum Hi Ho");
    Expect(L"play Tum Hi Ho.", Command::Search, L"Tum Hi Ho");
    Expect(L"Can you play Blinding Lights, please?", Command::Search, L"Blinding Lights");
    Expect(L"Hey, play Hello by Adele for me.", Command::Search, L"Hello by Adele");
    Expect(L"could you put on some lofi", Command::Search, L"some lofi");
    Expect(L"I want to listen to Naatu Naatu", Command::Search, L"Naatu Naatu");
    Expect(L"i want to hear Circles", Command::Search, L"Circles");
    Expect(L"playing in the shadows", Command::Search, L"playing in the shadows");
    Expect(L"Please Please Me", Command::Search, L"Please Please Me");
    Expect(L"Please Please Please", Command::Search, L"Please Please Please");
    Expect(L"Hey Jude", Command::Search, L"Hey Jude");
    Expect(L"hey play Hey Ya", Command::Search, L"Hey Ya");
    Expect(L"Play That Funky Music", Command::Search, L"That Funky Music");
    Expect(L"play Play That Funky Music", Command::Search, L"Play That Funky Music");
    Expect(L"Stop by Spice Girls", Command::Search, L"Stop by Spice Girls");
    Expect(L"Next to Me", Command::Search, L"Next to Me");
    Expect(L"Play Now and Then by The Beatles", Command::Search, L"Now and Then by The Beatles");
    Expect(L"I Was Made for Loving You, Baby", Command::Search, L"I Was Made for Loving You, Baby");

    for (const wchar_t* list : {L"Play X, then Y, then Z, and then end it with A.",
                                L"Play X then Y then Z and finish with A for me",
                                L"Play X. Then Y. Then Z. End with A.", L"Play\nX\r\nY\n\nZ\r\nA", L"X; Y; Z; A"}) {
        const Request request = ParseRequest(list);
        assert(request.command == Command::Search && request.query == L"X");
        assert((request.following == std::vector<std::wstring>{L"Y", L"Z", L"A"}));
    }

    assert(EncodeQuery(L"abcXYZ019-._~") == "abcXYZ019-._~");
    assert(EncodeQuery(L"a b") == "a%20b");
    assert(EncodeQuery(L"\"&calc&\"") == "%22%26calc%26%22");
    assert(EncodeQuery(L"100% #1") == "100%25%20%231");
    assert(EncodeQuery(L"a\nb\r\0c") == "a%0Ab%0D");  // a literal stops at NUL
    assert(EncodeQuery(std::wstring_view(L"a\0b", 3)) == "a%00b");
    assert(EncodeQuery(L"\x0C24\x0C46") == "%E0%B0%A4%E0%B1%86");  // Telugu
    assert(EncodeQuery(L"\xD83C\xDFB5") == "%F0%9F%8E%B5");        // surrogate pair

    Track track;
    assert(ParseTrack("fsiPzT50ZiM\tTum Hi Ho\tArijit Singh, Mithoon, Mithoon\r", track));
    assert(track.id == "fsiPzT50ZiM" && track.title == L"Tum Hi Ho" && track.artist == L"Arijit Singh, Mithoon");
    assert(ParseTrack("a_b-1\tTitle\tNA", track) && track.artist.empty());
    assert(!ParseTrack("bad id\tTitle\tArtist", track));
    assert(!ParseTrack("x\"&calc\tTitle\tArtist", track));
    assert(!ParseTrack("WARNING: something went wrong", track));
    assert(!ParseTrack("abc\tonly two fields", track));

    const std::string hash(64, 'a');
    const std::string sums = std::string(64, 'b') + "  yt-dlp.exe.sig\n" + hash + "  yt-dlp.exe\r\n";
    assert(ChecksumFor(sums, "yt-dlp.exe") == hash);
    assert(ChecksumFor(sums, "yt-dlp").empty());
    assert(ChecksumFor("", "yt-dlp.exe").empty());

    puts("request_test: ok");
    return 0;
}
