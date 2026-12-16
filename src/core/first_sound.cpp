// first_sound.cpp - see first_sound.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/first_sound.hpp"

#include <algorithm>
#include <cmath>
#include <cctype>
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

bool playsTheRadioThereIs(const Startup& s) { return s.setupPlays || (s.owed && !s.newProfile && (s.savedRadioKept || s.radioOpen)); }

bool runsHere(const Startup& s) {
    if (s.optIn != nullptr && s.optIn[0] == '0') { return false; }
    const bool firstRun = s.newProfile || s.owed || (s.bounded && !s.settingsLoaded);
    return shouldStart(firstRun, s.bounded || s.testRun, s.optIn != nullptr && s.optIn[0] == '1', !playsTheRadioThereIs(s) && s.savedRadioKept, !playsTheRadioThereIs(s) && s.radioOpen);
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

std::string soapyDriverKey(std::string_view args) {
    std::size_t pos = 0;
    while (pos <= args.size()) {
        std::size_t end = args.find(',', pos);
        if (end == std::string_view::npos) { end = args.size(); }
        std::string_view field = args.substr(pos, end - pos);
        const std::size_t eq = field.find('=');
        if (eq != std::string_view::npos) {
            std::string_view name = field.substr(0, eq);
            std::string_view value = field.substr(eq + 1);
            const auto trim = [](std::string_view& v) {
                while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) { v.remove_prefix(1); }
                while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) { v.remove_suffix(1); }
            };
            trim(name);
            trim(value);
            std::string lowerName(name);
            for (char& c : lowerName) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
            if (lowerName == "driver") {
                std::string key(value);
                for (char& c : key) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
                return key;
            }
        }
        if (end == args.size()) { break; }
        pos = end + 1;
    }
    return {};
}

bool soapyHearsFm(std::string_view args) {
    const std::string key = soapyDriverKey(args);
    for (const char* family : {"uhd", "rtlsdr", "hackrf", "airspy", "airspyhf", "hydrasdr", "sdrplay", "miri", "mirisdr", "sddc"}) {
        if (key == family) { return true; }
    }
    return false;
}

std::vector<double> safeRateOrder(const std::vector<double>& offered, double maxHz) {
    std::vector<double> out;
    const auto ok = [maxHz](double r) { return !(maxHz > 0.0) || r <= maxHz + 1.0; };
    const auto has = [&offered](double r) { return std::any_of(offered.begin(), offered.end(), [r](double o) { return std::fabs(o - r) < 1.0; }); };
    for (const double r : {2048000.0, 2400000.0, 2000000.0, 2500000.0, 1920000.0, 1800000.0}) {
        if (has(r) && ok(r)) { out.push_back(r); }
    }
    std::vector<double> rest = offered;
    std::sort(rest.begin(), rest.end());
    for (const double r : rest) {
        if (r >= 1.0e6 && ok(r) && std::none_of(out.begin(), out.end(), [r](double o) { return std::fabs(o - r) < 1.0; })) { out.push_back(r); }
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
        case Result::WeakSignal: return "only weak signals found";
        case Result::NotFmRadio: return "the radio does not cover the FM band";
        case Result::NoSafeRate: return "the radio offers no safe sample rate";
        case Result::Undecided: return "the band was not fully looked at";
    }
    return "unknown";
}

const char* Controller::logText() const {
    if (!again_ || looks_ == 0) { return resultName(result_); }
    if (result_ == Result::UserTookOver) { return resultName(result_); }
    if (wentBack_) {
        if (result_ == Result::Playing) { return "looked again, back to where the person was"; }
        if (result_ == Result::Undecided) { return "looked again, the band was not fully looked at, back to where the person was"; }
        if (result_ == Result::WeakSignal) { return "looked again, only weak signals found, back to where the person was"; }
        return "looked again, no station found, back to where the person was";
    }
    if (result_ == Result::Playing) { return "looked again, nothing to go back to, playing the strongest station"; }
    return resultName(result_);
}

std::string Controller::line() const {
    if (again_) { return {}; }   // asked for by a key: the list of stations is the answer, and the person is back where they were
    if (result_ == Result::Playing) { return cascade::i18n::tr(kPlayingEnglish); }
    if (result_ == Result::WeakSignal) { return cascade::i18n::tr(kWeakSignalEnglish); }
    if (result_ == Result::NoStation) { return cascade::i18n::tr(kNoStationEnglish); }
    return {};
}

std::string Controller::refusal() const {
    if (!again_) { return {}; }
    if (result_ == Result::NoRadio || result_ == Result::OpenFailed) { return cascade::i18n::tr("The chosen source cannot look for stations. Choose a radio that receives FM, then look again."); }
    if (result_ == Result::NotFmRadio) { return cascade::i18n::tr("This radio does not receive the FM band, so it cannot look for FM stations."); }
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

// A LOOK: every centre of the plan once, the ones no frame was judged at in an earlier look first. A look after the second (taken only because centres are still
// unjudged: the earlier looks were cut short by time) visits those centres alone.
void Controller::startLook(std::vector<Action>& out, const View& v) {
    ++looks_;
    lookStartS_ = v.nowS;
    order_.clear();
    for (std::size_t i = 0; i < centres_.size(); ++i) {
        if (heard_[i] == 0) { order_.push_back(i); }
    }
    if (looks_ <= kMaxLooks) {
        for (std::size_t i = 0; i < centres_.size(); ++i) {
            if (heard_[i] != 0) { order_.push_back(i); }
        }
    }
    pos_ = 0;
    step_ = order_[0];
    command(out, centres_[step_], v);
}

// THE END OF A LOOK. A station ends it at once. With none, a further look is taken when the radio gave frames at all (a radio that gave none has nothing to look again
// with: it ends as it always did): the second look always, and more while a centre of the band has still had no settled frame and the total bound is not spent (a look
// cut short by time decided nothing about the centres it did not reach, 14 Dec). The end is the answer: the strongest station, else the strongest signal, else "no
// station" - which is said ONLY when every centre was looked at; a band not fully looked at is "undecided", and nothing is said.
void Controller::finishLook(std::vector<Action>& out, const View& v) {
    signal_ = look_.finding();
    bool unjudged = false;
    for (const char h : heard_) { unjudged = unjudged || h == 0; }
    const bool timeLeft = v.nowS - scanStartS_ < kScanTotalBudgetS;
    if (!best_.found && framesJudged_ > 0 && timeLeft && (looks_ < kMaxLooks || unjudged)) {
        startLook(out, v);
        return;
    }
    double hz = 0.0;
    Result r = Result::NoStation;
    if (best_.found) {
        hz = best_.hz;
        r = Result::Playing;
    } else if (signal_.heard) {
        hz = std::floor(signal_.hz / kGridHz + 0.5) * kGridHz;   // on the grid the stations are on
        hz = std::min(std::max(hz, std::ceil(band_.loHz / kGridHz) * kGridHz), std::floor(band_.hiHz / kGridHz) * kGridHz);
        r = Result::WeakSignal;
    } else {
        // a place in the middle of the band to start from by hand
        hz = std::floor((band_.loHz + band_.hiHz) / 2.0 / kGridHz) * kGridHz;
        if (unjudged && framesJudged_ > 0) { r = Result::Undecided; }
    }
    // a look asked for again leaves the person where they were listening, when that was in the band - but not on an empty place when stations were found (0.99.122)
    wentBack_ = again_ && returnHz_ >= band_.loHz - kGridHz / 2.0 && returnHz_ <= band_.hiHz + kGridHz / 2.0;
    if (wentBack_ && best_.found) {
        const cascade::core::signal::Place there = look_.at(returnHz_);
        wentBack_ = !there.judged || there.heard;   // not looked at: nothing is known about it, so back
    }
    if (wentBack_) { hz = returnHz_; }
    tunedHz_ = hz;
    out.push_back({Op::Tune, hz, {}});
    end(r, v);
}

std::vector<Action> Controller::tick(const View& v) {
    std::vector<Action> out;
    if (phase_ == Phase::Done) { return out; }
    if (!started_) {
        started_ = true;
        startS_ = v.nowS;
        phaseS_ = v.nowS;
        // lookAgain and the setup only: everywhere else, a source the person chose before first sound began is their hand
        if (again_ || adopt_ || fromNow_) { picksBase_ = v.sourcePicks; }
    }
    const auto enter = [&](Phase p) {
        phase_ = p;
        phaseS_ = v.nowS;
    };
    // A CHOICE OF A SOURCE IS THE PERSON'S HAND (0.99.119): the signal generator picked again, a file or a sound card leaves no radio open, so the flags below never
    // showed it. The one choice that is ours is our own open.
    if (adopt_ && phase_ == Phase::Find) { picksBase_ = v.sourcePicks; }   // the engine may count the setup's pick a moment after we start
    if (v.sourcePicks > picksBase_ + (openAsked_ ? 1u : 0u)) {
        end(Result::UserTookOver, v);
        return out;
    }
    switch (phase_) {
        case Phase::Find:
            if (again_) {
                // ASKED FOR AGAIN: the source the person chose looks, or nothing does. No radio is ever searched for, opened or selected here (0.99.121 opened the
                // real radio over a chosen test radio and saved it as the person's choice). Nothing changes but where it listens, and that is put back.
                if (v.opening) {   // their radio is still opening: wait for it
                    if (v.nowS - startS_ >= kOpenWaitS) { end(Result::OpenFailed, v); }
                } else if (!v.deviceOpen) {   // the test radio, a file, a sound card, or a radio that is not open
                    end(Result::NoRadio, v);
                } else if (v.rangeKnown && (v.rangeLoHz > band_.loHz || v.rangeHiHz < band_.hiHz)) {
                    end(Result::NotFmRadio, v);
                } else {
                    returnHz_ = v.tunedHz;
                    enter(Phase::StartScan);
                }
            } else if (adopt_) {   // the radio the setup chose: it is the one played, and nothing else is opened if it did not come up
                if (v.deviceOpen || v.opening) {
                    enter(Phase::Open);
                } else if (v.nowS - startS_ >= kOpenWaitS) {
                    end(Result::OpenFailed, v);
                }
            } else if (v.deviceOpen || v.opening) {   // a radio we did not ask for: the person's, or the program's own
                end(Result::UserTookOver, v);
            } else if (!v.radioId.empty()) {
                out.push_back({Op::OpenRadio, 0.0, v.radioId});
                openAsked_ = true;
                soapy_ = false;
                enter(Phase::Open);
            } else if (!v.soapyId.empty() && v.nowS - startS_ >= kAskScanAfterS + 1.0) {
                // NO NATIVE RADIO HEARS FM and a SoapySDR one is listed (a USRP B200): the same walk, receive only. (The one second is the native list's: a native radio
                // is always preferred, and the list answers the native scan within it.)
                out.push_back({Op::OpenRadio, 0.0, v.soapyId});
                openAsked_ = true;
                soapy_ = true;
                enter(Phase::Open);
            } else if (v.nowS - startS_ >= (askedSoapy_ ? std::max(kRadioWaitS, soapyAskedS_ - startS_ + kSoapyWaitS) : kRadioWaitS)) {
                end(Result::NoRadio, v);
            } else if (!askedScan_ && v.nowS - startS_ >= kAskScanAfterS) {
                askedScan_ = true;
                out.push_back({Op::ScanDevices, 0.0, {}});
            } else if (askedScan_ && !askedSoapy_ && v.nowS - startS_ >= kAskSoapyAfterS) {
                // still no radio that hears FM natively: the whole search, which finds the SoapySDR radios (once)
                askedSoapy_ = true;
                soapyAskedS_ = v.nowS;
                out.push_back({Op::ScanAll, 0.0, {}});
            }
            break;
        case Phase::Open:
            sawOpening_ = sawOpening_ || v.opening;
            if (v.deviceOpen && !v.opening) {
                if (adopt_) { soapy_ = v.openIsSoapy; }
                enter(Phase::Range);
            } else if ((sawOpening_ && !v.opening && v.nowS - phaseS_ > 0.3) || v.nowS - phaseS_ >= kOpenWaitS) {
                end(Result::OpenFailed, v);   // the program's own sentence says why
            }
            break;
        case Phase::Range: {
            // WHAT THE RADIO CAN TUNE decides whether "no FM station" would be true of it at all: a radio whose range stops short of the band is told nothing here.
            if (!v.deviceOpen) {
                end(Result::UserTookOver, v);
                break;
            }
            if (!v.rangeKnown && soapy_ && v.nowS - phaseS_ < kRangeWaitS) { break; }   // a native radio is not waited for: it is scanned at once, as before
            if (v.rangeKnown && (v.rangeLoHz > band_.loHz || v.rangeHiHz < band_.hiHz)) {
                end(Result::NotFmRadio, v);
                break;
            }
            rates_ = safeRateOrder(v.rates, soapy_ ? kSoapyMaxRateHz : 0.0);
            rateIndex_ = 0;
            rateAsked_ = false;
            enter(Phase::Rate);
            break;
        }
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
            if (soapy_ && v.sampleRateHz > kSoapyMaxRateHz + 1.0) {   // too wide for USB 2, and no rate below it could be put in force
                end(Result::NoSafeRate, v);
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
            heard_.assign(centres_.size(), 0);
            looks_ = 0;
            framesJudged_ = 0;
            look_.clear();
            startLook(out, v);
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
            const bool newFrame = v.bins != nullptr && v.binCount > 0 && v.frameSeq != lastSeq_;
            const bool accepted = reachedS_ >= 0.0 && v.nowS - reachedS_ >= kSettleS && newFrame && std::fabs(v.frameCentreHz - target) <= kCentreToleranceHz;
            if (trace_ && newFrame) {
                FrameTrace t;
                t.look = looks_;
                t.step = step_;
                t.sinceScanS = v.nowS - scanStartS_;
                t.sinceCommandS = v.nowS - stepS_;
                t.sinceReachedS = reachedS_ < 0.0 ? -1.0 : v.nowS - reachedS_;
                t.frameCentreHz = v.frameCentreHz;
                t.targetHz = target;
                t.spanHz = v.frameSpanHz;
                t.accepted = accepted;
                t.bins = v.bins;
                t.binCount = v.binCount;
                trace_(t);
            }
            if (accepted) {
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
            const bool outOfTime = v.nowS - lookStartS_ >= kScanBudgetS || v.nowS - scanStartS_ >= kScanTotalBudgetS;
            if (!full && !late && !outOfTime) { break; }
            if (frames_ > 0) {
                std::vector<float> mean(sum_.size());
                for (std::size_t i = 0; i < sum_.size(); ++i) { mean[i] = static_cast<float>(10.0 * std::log10(sum_[i] / frames_ + 1e-30)); }
                scoreFrame(mean.data(), mean.size(), target, spanHz_, band_, best_);
                look_.addStep(mean.data(), mean.size(), target, spanHz_);
                heard_[step_] = 1;
                ++framesJudged_;
            }
            ++pos_;
            if (pos_ < order_.size() && !outOfTime) {
                step_ = order_[pos_];
                command(out, centres_[step_], v);
                break;
            }
            finishLook(out, v);
            break;
        }
        case Phase::Done:
            break;
    }
    return out;
}

}  // namespace cascade::core::firstsound
