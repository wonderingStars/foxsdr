// test_engine_api_standin_everywhere.cpp - THE SIGNAL GENERATOR NEVER STANDS IN FOR A SOURCE WITHOUT SAYING SO (lane RF2, 0.99.120; "radio fails to open").
//
// The engine says it with fact.source.standin and a sentence (core/source_fallback.hpp). A radio did; the first radio's saved I/Q file and saved sound card did not.
//   A  a saved I/Q file that is gone at start-up;
//   B  a saved sound card that is not connected at start-up;
//   C  a saved sound card that will not open at start-up;
//   D  choosing the signal generator afterwards ends it.
//
// No real radio and no real sound card: the card list and its open are this file's.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "source/soundcard_source.hpp"
#include "wire1_rig.hpp"

namespace {

constexpr const char* kCard = "Line In (Stand-in Card)";
constexpr const char* kHostApi = "Windows WASAPI";
constexpr const char* kTail = "The receiver is running on the signal generator.";

std::atomic<bool> g_cardListed{false};

class RefusingCard final : public cascade::source::SoundCardBackend {
public:
    std::vector<cascade::source::SoundCardDevice> listDevices() override {
        std::vector<cascade::source::SoundCardDevice> v;
        if (g_cardListed.load()) {
            cascade::source::SoundCardDevice d;
            d.index = 0;
            d.name = kCard;
            d.hostApi = kHostApi;
            d.maxInputChannels = 2;
            d.defaultRateHz = 48000.0;
            d.isDefault = true;
            cascade::source::SoundCardRate rate{};
            rate.hz = 48000.0;
            d.rates.push_back(rate);
            v.push_back(d);
        }
        return v;
    }
    bool open(const cascade::source::SoundCardDevice&, int, double, bool, PushFn, void*, std::string& error) override {
        error = "stand-in card: the input is in use";
        return false;
    }
    void close() override {}
    bool alive() override { return false; }
};
std::shared_ptr<cascade::source::SoundCardBackend> makeRefusingCard() { return std::make_shared<RefusingCard>(); }

bool has(const std::string& hay, const char* needle) { return hay.find(needle) != std::string::npos; }

AppConfig savedCard() {
    AppConfig c;
    c.sourceKind = "soundcard";
    c.soundCard.device = kCard;
    c.soundCard.hostApi = kHostApi;
    return c;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Access::installHooks();
    Access::setSoundCardBackend(&makeRefusingCard);

    // A
    {
        AppConfig c;
        c.sourceKind = "file";
        c.iqFilePath = "rf2-no-such-folder/rf2-missing-recording.wav";
        Rig r(&c);
        r.pump(5);
        std::printf("    A line: '%s' standin=%s\n", r.fact("status.sourceError").c_str(), r.fact("source.standin").c_str());
        CHECK(r.fact("source.standin") == "1");
        CHECK(has(r.fact("status.sourceError"), "rf2-missing-recording.wav did not open"));
        CHECK(has(r.fact("status.sourceError"), kTail));
    }

    // B and D
    {
        g_cardListed = false;
        const AppConfig c = savedCard();
        Rig r(&c);
        CHECK(r.until([&] { return has(r.fact("status.soundCardMissing"), "is not connected"); }));
        r.pump(3);
        std::printf("    B standin=%s\n", r.fact("source.standin").c_str());
        CHECK(r.fact("source.standin") == "1");
        (void)r.send(testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, "siggen"));
        r.pump(5);
        CHECK(r.fact("source.standin") == "0");
    }

    // C
    {
        g_cardListed = true;
        const AppConfig c = savedCard();
        Rig r(&c);
        CHECK(r.until([&] { return has(r.fact("status.sourceError"), "stand-in card"); }));
        r.pump(3);
        std::printf("    C line: '%s' standin=%s\n", r.fact("status.sourceError").c_str(), r.fact("source.standin").c_str());
        CHECK(r.fact("source.standin") == "1");
        CHECK(has(r.fact("status.sourceError"), " did not open"));
        CHECK(has(r.fact("status.sourceError"), kTail));
    }

    return check::finish("test_engine_api_standin_everywhere");
}
