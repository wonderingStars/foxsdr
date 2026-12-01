// list_age.hpp - HOW OLD THE PLUGIN LIST IN HAND IS, in words (0.99.118, lane E33: "the newest version on a press").
//
// The one sentence the engine writes into the install error when a press could not read the catalogue again (Engine::staleListLine), and the one the new window's
// "go on with this list?" sheet shows (slint/notices_logic.cpp). Both say the same thing, so there is one function.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <string>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

namespace cascade::core {

// `readTime`: seconds since the epoch of the read behind the list (0: not known). `nowUnix`: now. "a minute ago" up to two minutes, then minutes, hours, days.
inline std::string listAgeWords(std::int64_t readTime, std::int64_t nowUnix) {
    using cascade::i18n::tr;
    if (readTime <= 0) { return tr("at a time that was not kept"); }
    const std::int64_t s = nowUnix > readTime ? nowUnix - readTime : 0;
    std::string out;
    if (s < 120) { return tr("a minute ago"); }
    if (s < 7200) {
        formatUtf8(out, tr("%lld minutes ago"), static_cast<long long>(s / 60));
    } else if (s < 172800) {
        formatUtf8(out, tr("%lld hours ago"), static_cast<long long>(s / 3600));
    } else {
        formatUtf8(out, tr("%lld days ago"), static_cast<long long>(s / 86400));
    }
    return out;
}

// "The plugin list could not be read again (<why>). The list in hand was read <age>."
inline std::string listStaleSentence(const std::string& why, std::int64_t readTime, std::int64_t nowUnix) {
    return formatText(cascade::i18n::tr("The plugin list could not be read again (%s). The list in hand was read %s."), why.c_str(),
                      listAgeWords(readTime, nowUnix).c_str());
}

}  // namespace cascade::core
