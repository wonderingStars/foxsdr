// first_sound.cpp - see first_sound.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/first_sound.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace cascade::core::firstsound {

bool shouldStart(bool firstRun, bool bounded, bool optedIn, bool savedRadioKept, bool radioOpen) {
    if (!firstRun || savedRadioKept || radioOpen) { return false; }
    return !bounded || optedIn;
}

bool runsHere(const Startup& s) {
    if (s.optIn != nullptr && s.optIn[0] == '0') { return false; }
    const bool firstRun = s.newProfile || (s.bounded && !s.settingsLoaded);
    return shouldStart(firstRun, s.bounded || s.testRun, s.optIn != nullptr && s.optIn[0] == '1', s.savedRadioKept, s.radioOpen);
}

Band fmBandFor(std::string_view isoCountry) {
    if (isoCountry.size() == 2 && (isoCountry[0] == 'J' || isoCountry[0] == 'j') && (isoCountry[1] == 'P' || isoCountry[1] == 'p')) {
        return Band{76.0e6, 95.0e6};
    }
    return Band{};
}

std::string systemCountry() {
#if defined(_WIN32)
    // GetUserDefaultGeoName (winnls.h, Windows 10 1709): the user's own country/region as a two-letter code. Looked up at run time, so an older Windows simply says
    // nothing. A numeric UN M.49 region ("001") is not a country and is left out.
    using Fn = int(WINAPI*)(LPWSTR, int);
    const HMODULE kernel = ::GetModuleHandleW(L"kernel32.dll");
    const auto fn = kernel != nullptr ? reinterpret_cast<Fn>(reinterpret_cast<void*>(::GetProcAddress(kernel, "GetUserDefaultGeoName"))) : nullptr;
    wchar_t name[8] = {0};
    if (fn == nullptr || fn(name, 8) != 3) { return {}; }  // two letters and the terminator
    std::string out;
    for (int i = 0; i < 2; ++i) {
        if (name[i] < L'A' || name[i] > L'Z') { return {}; }
        out += static_cast<char>(name[i]);
    }
    return out;
#else
    // POSIX: the territory of the locale, "ja_JP.UTF-8" -> "JP".
    for (const char* var : {"LC_ALL", "LANG"}) {
        const char* v = std::getenv(var);
        if (v == nullptr) { continue; }
        const std::string s = v;
        const std::size_t at = s.find('_');
        if (at != std::string::npos && at + 2 < s.size() && s[at + 1] >= 'A' && s[at + 1] <= 'Z' && s[at + 2] >= 'A' && s[at + 2] <= 'Z') {
            return s.substr(at + 1, 2);
        }
    }
    return {};
#endif
}

bool hearsFmBroadcast(std::string_view k) {
    for (const char* family : {"rtlsdr", "airspy", "airspyhf", "hackrf", "sdrplay", "mirisdr", "hydrasdr"}) {
        if (k == family) { return true; }
    }
    return false;
}

std::vector<double> safeRateOrder(const std::vector<double>& offered) {
    std::vector<double> out;
    const auto has = [&offered](double r) { return std::any_of(offered.begin(), offered.end(), [r](double o) { return std::fabs(o - r) < 1.0; }); };
    for (const double r : {2048000.0, 2400000.0, 2000000.0, 2500000.0, 1920000.0, 1800000.0}) {
        if (has(r)) { out.push_back(r); }
    }
    std::vector<double> rest = offered;
    std::sort(rest.begin(), rest.end());
    for (const double r : rest) {
        if (r >= 1.0e6 && std::none_of(out.begin(), out.end(), [r](double o) { return std::fabs(o - r) < 1.0; })) { out.push_back(r); }
    }
    return out;
}

namespace {

constexpr double kGridHz = 100000.0;
constexpr double kUsableHalf = 0.40;       // of the span: a channel is judged within this of the centre (the filters roll off beyond it)
constexpr double kChannelHalfHz = 75000.0;
constexpr double kDcHalfHz = 6000.0;       // the radio's own centre spike
constexpr double kStationSnrDb = 12.0;
constexpr double kWideAboveFloorDb = 6.0;
constexpr double kWideFraction = 0.35;

}  // namespace

std::vector<double> scanCentres(const Band& band, double spanHz) {
    std::vector<double> out;
    // The step: the usable middle, down to a whole number of channels, so every centre sits half way between two of them.
    const double step = std::floor(2.0 * kUsableHalf * spanHz / kGridHz) * kGridHz;
    if (!(step >= kGridHz) || !(band.hiHz > band.loHz)) { return out; }
    for (double lo = band.loHz; ; lo += step) {
        // Rounded DOWN onto the half-channel: rounded up, the band's first channel would fall just outside the first capture.
        const double c = std::floor((lo + step / 2.0 - kGridHz / 2.0) / kGridHz + 1e-6) * kGridHz + kGridHz / 2.0;
        out.push_back(c);
        if (c + kUsableHalf * spanHz >= band.hiHz) { break; }
        if (out.size() > 400) { break; }
    }
    return out;
}

void scoreFrame(const float* binsDb, std::size_t n, double centreHz, double spanHz, const Band& band, Station& best) {
    if (binsDb == nullptr || n < 16 || !(spanHz > 0.0)) { return; }
    const double binHz = spanHz / static_cast<double>(n);
    const double firstHz = centreHz - spanHz / 2.0 + binHz / 2.0;
    const auto hzOf = [&](std::size_t i) { return firstHz + static_cast<double>(i) * binHz; };
    // THE FLOOR of this frame: the 20th percentile of the middle of it, so a band full of stations still has one.
    std::vector<float> levels;
    levels.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double off = std::fabs(hzOf(i) - centreHz);
        if (off <= 0.45 * spanHz && off > kDcHalfHz && std::isfinite(binsDb[i])) { levels.push_back(binsDb[i]); }
    }
    if (levels.size() < 16) { return; }
    const std::size_t k = levels.size() / 5;
    std::nth_element(levels.begin(), levels.begin() + static_cast<std::ptrdiff_t>(k), levels.end());
    const double floorDb = levels[k];
    for (double f = std::ceil(band.loHz / kGridHz) * kGridHz; f <= band.hiHz + 1.0; f += kGridHz) {
        if (std::fabs(f - centreHz) > kUsableHalf * spanHz) { continue; }
        const double a = std::ceil((f - kChannelHalfHz - firstHz) / binHz);
        const double b = std::floor((f + kChannelHalfHz - firstHz) / binHz);
        double sum = 0.0;
        std::size_t count = 0, wide = 0;
        for (double x = std::max(0.0, a); x <= b && x < static_cast<double>(n); x += 1.0) {
            const std::size_t i = static_cast<std::size_t>(x);
            if (std::fabs(hzOf(i) - centreHz) <= kDcHalfHz || !std::isfinite(binsDb[i])) { continue; }
            sum += std::pow(10.0, binsDb[i] / 10.0);
            ++count;
            if (binsDb[i] > floorDb + kWideAboveFloorDb) { ++wide; }
        }
        if (count < 4 || !(sum > 0.0)) { continue; }
        const double levelDb = 10.0 * std::log10(sum / static_cast<double>(count));
        const double snr = levelDb - floorDb;
        if (snr < kStationSnrDb || static_cast<double>(wide) < kWideFraction * static_cast<double>(count)) { continue; }
        if (!best.found || levelDb > best.levelDb) {
            best.found = true;
            best.hz = f;
            best.levelDb = levelDb;
            best.snrDb = snr;
        }
    }
}

const char* resultName(Result r) {
    switch (r) {
        case Result::Pending: return "pending";
        case Result::Playing: return "playing the strongest station";
        case Result::NoStation: return "no station found";
        case Result::NoRadio: return "no radio listed";
        case Result::OpenFailed: return "the radio did not open";
        case Result::UserTookOver: return "the person took over";
    }
    return "unknown";
}

std::string Controller::line() const {
    if (result_ == Result::Playing) { return cascade::i18n::tr(kPlayingEnglish); }
    if (result_ == Result::NoStation) { return cascade::i18n::tr(kNoStationEnglish); }
    return {};
}

void Controller::end(Result r, const View& v) {
    result_ = r;
    phase_ = Phase::Done;
    elapsed_ = v.nowS - startS_;
}

void Controller::command(std::vector<Action>& out, double centreHz, const View& v) {
    ours_.push_back(centreHz);
    out.push_back({Op::SetCentre, centreHz, {}});
    stepS_ = v.nowS;
    reachedS_ = -1.0;
    frames_ = 0;
    sum_.clear();
}

// THE PERSON'S HAND: the radio closed, or a centre that is not one we put it at, held for a moment (a centre that comes straight back - the first-run setup tunes
// to add its bookmarks and puts the tuning back - is not somebody leaving).
bool Controller::tookOver(const View& v) {
    if (!v.deviceOpen && !v.opening) { return true; }
    bool one = false;
    for (const double c : ours_) { one = one || std::fabs(v.centreHz - c) <= kCentreToleranceHz; }
    if (one) {
        foreignSinceS_ = -1.0;
        return false;
    }
    if (foreignSinceS_ < 0.0) { foreignSinceS_ = v.nowS; }
    return v.nowS - foreignSinceS_ >= kForeignTuneS;
}

std::vector<Action> Controller::tick(const View& v) {
    std::vector<Action> out;
    if (phase_ == Phase::Done) { return out; }
    if (!started_) {
        started_ = true;
        startS_ = v.nowS;
        phaseS_ = v.nowS;
    }
    const auto enter = [&](Phase p) {
        phase_ = p;
        phaseS_ = v.nowS;
    };
    // A CHOICE OF A SOURCE IS THE PERSON'S HAND (0.99.119): the signal generator picked again, a file or a sound card leaves no radio open, so the flags below never
    // showed it. The one choice that is ours is our own open.
    if (v.sourcePicks > (openAsked_ ? 1u : 0u)) {
        end(Result::UserTookOver, v);
        return out;
    }
    switch (phase_) {
        case Phase::Find:
            if (v.deviceOpen || v.opening) {   // a radio we did not ask for: the person's, or the program's own
                end(Result::UserTookOver, v);
            } else if (!v.radioId.empty()) {
                out.push_back({Op::OpenRadio, 0.0, v.radioId});
                openAsked_ = true;
                enter(Phase::Open);
            } else if (v.nowS - startS_ >= kRadioWaitS) {
                end(Result::NoRadio, v);
            } else if (!askedScan_ && v.nowS - startS_ >= kAskScanAfterS) {
                askedScan_ = true;
                out.push_back({Op::ScanDevices, 0.0, {}});
            }
            break;
        case Phase::Open:
            sawOpening_ = sawOpening_ || v.opening;
            if (v.deviceOpen && !v.opening) {
                rates_ = safeRateOrder(v.rates);
                rateIndex_ = 0;
                rateAsked_ = false;
                enter(Phase::Rate);
            } else if ((sawOpening_ && !v.opening && v.nowS - phaseS_ > 0.3) || v.nowS - phaseS_ >= kOpenWaitS) {
                end(Result::OpenFailed, v);   // the program's own sentence says why
            }
            break;
        case Phase::Rate: {
            if (!v.deviceOpen) {
                end(Result::UserTookOver, v);
                break;
            }
            const bool inForce = rateIndex_ < rates_.size() && std::fabs(v.sampleRateHz - rates_[rateIndex_]) < 0.01 * rates_[rateIndex_];
            if (rateIndex_ >= rates_.size() || inForce) {
                enter(Phase::StartScan);
            } else if (!rateAsked_) {
                rateAsked_ = true;
                phaseS_ = v.nowS;
                out.push_back({Op::SetRate, rates_[rateIndex_], {}});
            } else if (v.nowS - phaseS_ >= kRateWaitS) {   // refused: the next one
                ++rateIndex_;
                rateAsked_ = false;
            }
            break;
        }
        case Phase::StartScan: {
            if (!v.deviceOpen) {
                end(Result::UserTookOver, v);
                break;
            }
            if (!v.running) { out.push_back({Op::Run, 0.0, {}}); }
            out.push_back({Op::SetModeWfm, 0.0, {}});
            spanHz_ = v.sampleRateHz;
            centres_ = scanCentres(band_, spanHz_);
            ours_.assign(1, v.centreHz);
            step_ = 0;
            lastSeq_ = v.frameSeq;
            scanStartS_ = v.nowS;
            if (centres_.empty()) {
                end(Result::NoStation, v);
                break;
            }
            command(out, centres_[0], v);
            enter(Phase::Scan);
            break;
        }
        case Phase::Scan: {
            if (tookOver(v)) {
                end(Result::UserTookOver, v);
                break;
            }
            const double target = centres_[step_];
            if (reachedS_ < 0.0 && std::fabs(v.centreHz - target) <= kCentreToleranceHz) { reachedS_ = v.nowS; }
            if (reachedS_ >= 0.0 && v.nowS - reachedS_ >= kSettleS && v.bins != nullptr && v.binCount > 0 && v.frameSeq != lastSeq_ &&
                std::fabs(v.frameCentreHz - target) <= kCentreToleranceHz) {
                lastSeq_ = v.frameSeq;
                if (sum_.size() != v.binCount) {
                    sum_.assign(v.binCount, 0.0);
                    frames_ = 0;
                }
                for (std::size_t i = 0; i < v.binCount; ++i) { sum_[i] += std::pow(10.0, std::isfinite(v.bins[i]) ? v.bins[i] / 10.0 : -30.0); }
                ++frames_;
                spanHz_ = v.frameSpanHz;
            }
            const bool full = frames_ >= kFramesPerStep;
            const bool late = v.nowS - stepS_ >= kStepWaitS;
            const bool outOfTime = v.nowS - scanStartS_ >= kScanBudgetS;
            if (!full && !late && !outOfTime) { break; }
            if (frames_ > 0) {
                std::vector<float> mean(sum_.size());
                for (std::size_t i = 0; i < sum_.size(); ++i) { mean[i] = static_cast<float>(10.0 * std::log10(sum_[i] / frames_ + 1e-30)); }
                scoreFrame(mean.data(), mean.size(), target, spanHz_, band_, best_);
            }
            ++step_;
            if (step_ < centres_.size() && !outOfTime) {
                command(out, centres_[step_], v);
                break;
            }
            // THE ANSWER: the strongest station, or a place in the middle of the band to start from by hand.
            const double hz = best_.found ? best_.hz : std::floor((band_.loHz + band_.hiHz) / 2.0 / kGridHz) * kGridHz;
            out.push_back({Op::Tune, hz, {}});
            end(best_.found ? Result::Playing : Result::NoStation, v);
            break;
        }
        case Phase::Done:
            break;
    }
    return out;
}

}  // namespace cascade::core::firstsound
