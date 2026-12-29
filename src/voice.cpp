// One short listening session with Windows speech recognition. Nothing is kept once it ends.
#include "notch.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Media.SpeechRecognition.h>

#include <mutex>
#include <thread>

using namespace winrt::Windows::Media::SpeechRecognition;
using winrt::Windows::Globalization::Language;

namespace notch {

struct Listening {
    std::mutex mutex;
    bool cancelled = false;
    winrt::Windows::Foundation::IAsyncOperation<SpeechRecognitionResult> operation{nullptr};
};

namespace {

// The user's own locale when dictation supports it, else the system speech language.
Language PreferredLanguage() {
    wchar_t locale[LOCALE_NAME_MAX_LENGTH]{};
    GetUserDefaultLocaleName(locale, LOCALE_NAME_MAX_LENGTH);
    for (const Language& language : SpeechRecognizer::SupportedTopicLanguages())
        if (_wcsicmp(language.LanguageTag().c_str(), locale) == 0) return language;
    return SpeechRecognizer::SystemSpeechLanguage();
}

Speech Recognise(Listening& listening, HWND window, WPARAM ticket) {
    constexpr HRESULT online_speech_off = static_cast<HRESULT>(0x80045509);
    try {
        const SpeechRecognizer recognizer(PreferredLanguage());
        recognizer.Constraints().Append(SpeechRecognitionTopicConstraint(SpeechRecognitionScenario::WebSearch, L"music"));
        recognizer.Timeouts().InitialSilenceTimeout(std::chrono::seconds(8));
        recognizer.Timeouts().EndSilenceTimeout(std::chrono::milliseconds(1300));
        recognizer.HypothesisGenerated([window, ticket](auto&&, const auto& args) {
            Post(window, WM_NOTCH_VOICE, ticket, Speech{Speech::Partial, std::wstring(args.Hypothesis().Text())});
        });
        if (recognizer.CompileConstraintsAsync().get().Status() != SpeechRecognitionResultStatus::Success) return {Speech::Unavailable, {}};
        {
            const std::lock_guard lock(listening.mutex);
            if (listening.cancelled) return {Speech::Unavailable, {}};
            listening.operation = recognizer.RecognizeAsync();
        }
        const SpeechRecognitionResult result = listening.operation.get();
        switch (result.Status()) {
        case SpeechRecognitionResultStatus::Success:
            if (result.Confidence() == SpeechRecognitionConfidence::Rejected) return {Speech::Final, {}};
            return {Speech::Final, std::wstring(result.Text())};
        case SpeechRecognitionResultStatus::TimeoutExceeded:
        case SpeechRecognitionResultStatus::PauseLimitExceeded:
        case SpeechRecognitionResultStatus::AudioQualityFailure:
            return {Speech::Final, {}};
        default:
            return {Speech::Unavailable, {}};
        }
    } catch (const winrt::hresult_error& error) {
        return {error.code() == online_speech_off ? Speech::Off : Speech::Unavailable, {}};
    }
}

}  // namespace

std::shared_ptr<Listening> Listen(HWND window, WPARAM ticket) {
    auto listening = std::make_shared<Listening>();
    // Loading the recogniser takes a moment; the pill must not wait for it.
    std::thread([listening, window, ticket] {
        winrt::init_apartment();
        Speech speech = Recognise(*listening, window, ticket);
        Post(window, WM_NOTCH_VOICE, ticket, std::move(speech));
        {
            const std::lock_guard lock(listening->mutex);
            listening->operation = nullptr;
        }
        winrt::uninit_apartment();
    }).detach();
    return listening;
}

void Cancel(std::shared_ptr<Listening>& listening) {
    if (!listening) return;
    {
        const std::lock_guard lock(listening->mutex);
        listening->cancelled = true;
        if (listening->operation) listening->operation.Cancel();
    }
    listening.reset();
}

}  // namespace notch
