// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gui/module_census.hpp"

#include <cstdio>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

namespace cascade::gui {

using cascade::core::LoadedPlugin;
using cascade::i18n::tr;

bool moduleProvides(const LoadedPlugin& p, std::uint32_t capMask) {
    // A record that did not load carries no tables at all - the host nulls
    // every borrowed pointer on the way out - so asking about them would
    // answer "no" for a reason that has nothing to do with the question. The
    // caller wants the capability WORD for those, and censusModules reads it.
    if (!p.loaded) { return false; }

    // CASCADE_CAP_RECEIVER_LOCATOR (0.99.43) is a PURE PERMISSION BIT - no
    // table, no create/destroy, nothing borrowed from the plugin's image - so
    // it cannot go in the {bit, table} list below at all; it is read straight
    // off the capability word instead, the one thing every loaded record
    // carries whether or not it has a table for anything.
    if ((capMask & CASCADE_CAP_RECEIVER_LOCATOR) != 0u &&
        (p.capabilities & CASCADE_CAP_RECEIVER_LOCATOR) != 0u) {
        return true;
    }

    // ONE ENTRY PER BIT THIS ABI DEFINES, so the mapping is total over
    // CASCADE_CAP_ALL_KNOWN and a bit cannot be silently answered "no". A new
    // capability added to plugin_abi.h without a line here would be a module
    // this census could never see, which is the failure mode the whole file is
    // about.
    struct Entry {
        std::uint32_t bit;
        const void* table;
    };
    const Entry table[] = {
        {CASCADE_CAP_DECODER, p.decoder},
        {CASCADE_CAP_IQ_DECODER, p.iqDecoder},
        {CASCADE_CAP_IMAGE_DECODER, p.imageDecoder},
        {CASCADE_CAP_IMAGE_INPUT, p.imageInput},
        {CASCADE_CAP_TRACK_SOURCE, p.trackSource},
        {CASCADE_CAP_PANEL, p.panel},
        {CASCADE_CAP_INSTRUMENT, p.instrument},
        {CASCADE_CAP_HOST_CLIENT, p.hostClient},
        {CASCADE_CAP_PRESET, p.preset},
        {CASCADE_CAP_BASEMAP, p.basemap},
        {CASCADE_CAP_TRACK_INFO, p.trackInfo},
        // Target photos (0.99.98), on the track-info instance.
        {CASCADE_CAP_TRACK_PHOTO, p.trackPhoto},
        // Vertical rate, selected altitude and heading (0.99.121), on the track source's instance.
        {CASCADE_CAP_TRACK_EXTRA, p.trackExtra},
        // The audio-out table rides on another capability's instance and has
        // no create() of its own, which is exactly why it still needs a line
        // here: the record carries the pointer like any other, and without it
        // a module that plays sound answers "no" to being asked whether it
        // does. test_module_census walks CASCADE_CAP_ALL_KNOWN bit by bit
        // against this table so the next one cannot be forgotten either.
        {CASCADE_CAP_AUDIO_OUT, p.audioOut},
        // Host API level 1: transforms the demodulated audio in place.
        {CASCADE_CAP_AUDIO_PROCESSOR, p.audioProcessor},
        // Fields the host draws for the user (0.99.43).
        {CASCADE_CAP_SETTINGS_UI, p.settingsUi},
        {CASCADE_CAP_SETTING_CHOICES, p.settingChoices},   // wire-c
        {CASCADE_CAP_NOTICES, p.noticesApi},   // notices the host shows (0.99.118)
        // Audio to transmit (host API level 2, 0.99.74). Rides on a decoder instance like
        // the audio-out table, and for the same reason needs its own line.
        {CASCADE_CAP_TX_AUDIO, p.txAudio},
    };
    for (const Entry& e : table) {
        if ((capMask & e.bit) != 0u && e.table != nullptr) { return true; }
    }
    return false;
}

void countModule(ModuleCensus& c, const std::string& named, bool loaded, std::uint32_t capabilities, bool provides,
                 bool stopped, std::uint32_t capMask, bool idle) {
    if (!loaded) {
        // THE CAPABILITY WORD, not the table, on a record that did not
        // load: every borrowed pointer is nulled on the way out and the
        // bits are what survive.
        if ((capabilities & capMask) != 0u) {
            ++c.refused;
            if (c.refusedName.empty()) { c.refusedName = named; }
        } else if (capabilities == 0u) {
            ++c.unread;
        }
        return;
    }
    if (!provides) { return; }
    if (stopped) {
        ++c.stopped;
        if (c.stoppedName.empty()) { c.stoppedName = named; }
        return;
    }
    if (idle) {
        ++c.idle;
        if (c.idleName.empty()) { c.idleName = named; }
        return;
    }
    ++c.live;
}

ModuleCensus censusModules(const std::vector<LoadedPlugin>& plugins, std::uint32_t capMask,
                           const ModuleStoppedFn& isStopped, const ModuleIdleFn& isIdle) {
    ModuleCensus c;
    for (const LoadedPlugin& p : plugins) {
        const std::string file = cascade::core::pluginKey(p);
        const std::string named = p.name.empty() ? file : p.name;
        // A NULL PREDICATE IS NOT "NOTHING IS STOPPED". A caller with no stop
        // set to consult would otherwise have every stopped module counted as
        // live, which is the same class of wrong answer as the one this file
        // exists to remove; it is a programming error, and the empty function
        // is the only value it can take, so treat it as "cannot say" and
        // count nothing rather than counting it live.
        const bool provides = p.loaded && moduleProvides(p, capMask) && static_cast<bool>(isStopped);
        const bool stopped = provides && isStopped(file);
        // DORMANT IS NOT LIVE (0.99.73): the module is fitted, working as designed, and holds no
        // instance because nothing is using it. Counting it live would make a surface whose own
        // list is empty report a module that "did not start".
        const bool idle = provides && !stopped && isIdle && isIdle(file);
        countModule(c, named, p.loaded, p.capabilities, provides, stopped, capMask, idle);
    }
    return c;
}

// The clause every note ends with when a file in the folder was refused before
// the host could read what it was. Saying "nothing here decodes anything" while
// such a file sits in the folder would be a firmer claim than the evidence
// supports.
namespace {

void appendUnreadClause(std::string& s, int unread) {
    if (unread <= 0) { return; }
    std::string buf;
    // SINGULAR AND PLURAL ARE TWO WHOLE SENTENCES, not one with the English
    // "s" / "was" / "it was" filled in by %s - no catalogue can translate an
    // English word handed to it at run time.
    cascade::core::formatUtf8(buf,
                  unread == 1
                      ? tr(" %d file in the plugin folder was refused before the host could "
                           "read what it was - the Fitted modules window prints why.")
                      : tr(" %d files in the plugin folder were refused before the host could "
                           "read what they were - the Fitted modules window prints why."),
                  unread);
    s += buf;
}

}  // namespace

std::string trackSourceAbsenceNote(const ModuleCensus& c, const char* subject,
                                   const char* installRemedy) {
    std::string buf;
    // STOPPED FIRST, and ahead of every other answer, exactly as
    // gui::fittedState orders them: the user's own choice is not a fault, and
    // it is the one state where the module they need is already on the disk.
    if (c.stopped > 0) {
        std::string s;
        if (c.stopped == 1 && !c.stoppedName.empty()) {
            cascade::core::formatUtf8(buf,
                          tr("Nothing is publishing %s: \"%s\" is a track source and you "
                             "stopped it."),
                          subject, c.stoppedName.c_str());
            s = buf;
        } else {
            cascade::core::formatUtf8(buf,
                          tr("Nothing is publishing %s: %d fitted track sources are "
                             "stopped."),
                          subject, c.stopped);
            s = buf;
        }
        s += tr(" A stopped module stays fitted and is given no track source until you "
                "start it again - the key is on its row in the Fitted modules window.");
        return s;
    }
    if (c.refused > 0) {
        std::string s;
        if (c.refused == 1 && !c.refusedName.empty()) {
            // REFUSED, which is the word the Fitted modules window letters this
            // state in, rather than a second one meaning the same thing.
            cascade::core::formatUtf8(buf,
                          tr("Nothing is publishing %s: \"%s\" is a track source and the "
                             "host refused it."),
                          subject, c.refusedName.c_str());
            s = buf;
        } else {
            cascade::core::formatUtf8(buf,
                          tr("Nothing is publishing %s: %d fitted track sources were "
                             "refused."),
                          subject, c.refused);
            s = buf;
        }
        s += tr(" It is fitted already, so there is nothing to fetch: the Fitted modules "
                "window prints the host's own reason for refusing it, verbatim.");
        return s;
    }
    if (c.live == 0 && c.idle > 0) {
        // LANE E35: fitted, working, and nothing is using it: IDLE, which is not a fault. It begins when the person presses START or SHOW (or a preset of it).
        if (c.idle == 1 && !c.idleName.empty()) {
            cascade::core::formatUtf8(buf,
                          tr("Nothing is publishing %s: \"%s\" is a track source and it is idle, not failed. "
                             "Press its START or SHOW key on the Plugins page and it begins."),
                          subject, c.idleName.c_str());
        } else {
            cascade::core::formatUtf8(buf,
                          tr("Nothing is publishing %s: %d fitted track sources are idle, not failed. "
                             "Press a plugin's START or SHOW key on the Plugins page and it begins."),
                          subject, c.idle);
        }
        return buf;
    }
    if (c.live > 0) {
        cascade::core::formatUtf8(buf,
                      tr("Nothing is publishing %s: a fitted track source did not start - "
                         "the host asked it for one and was given none. Nothing needs "
                         "fetching; the module itself failed."),
                      subject);
        return buf;
    }
    cascade::core::formatUtf8(buf,
                  tr("No fitted module publishes tracks of any kind, so there are no %s "
                     "here. %s"),
                  subject, installRemedy);
    std::string s = buf;
    appendUnreadClause(s, c.unread);
    return s;
}

std::string decoderAbsenceNote(const ModuleCensus& c) {
    std::string buf;
    // THE SAME FOUR ANSWERS IN THE SAME ORDER as the track-source note above,
    // because they are answers to the same question about the same records.
    // Only the last of them mentions fitting anything.
    if (c.stopped > 0) {
        std::string s;
        if (c.stopped == 1 && !c.stoppedName.empty()) {
            // "carries a decoder", never "decodes ADS-B": the descriptor
            // declares the capability and says nothing whatever about what the
            // module decodes. See the header.
            cascade::core::formatUtf8(buf,
                          tr("Nothing is decoding: \"%s\" carries a decoder and you "
                             "stopped it."),
                          c.stoppedName.c_str());
            s = buf;
        } else {
            // Reached with two or more, and - only in theory - with one whose
            // descriptor carried no name. A loaded record always has one, since
            // MissingName is a refusal, so the singular is written out for
            // correctness rather than for a state anyone will see.
            cascade::core::formatUtf8(buf,
                          c.stopped == 1
                              ? tr("Nothing is decoding: %d fitted decoder is stopped.")
                              : tr("Nothing is decoding: %d fitted decoders are stopped."),
                          c.stopped);
            s = buf;
        }
        s += tr(" A stopped module stays fitted and is fed no signal until you start it "
                "again - the Fitted modules window letters it STOPPED and the key "
                "is on its row.");
        return s;
    }
    if (c.refused > 0) {
        std::string s;
        if (c.refused == 1 && !c.refusedName.empty()) {
            cascade::core::formatUtf8(buf,
                          tr("Nothing is decoding: \"%s\" carries a decoder and the host "
                             "refused it."),
                          c.refusedName.c_str());
            s = buf;
        } else {
            cascade::core::formatUtf8(buf,
                          c.refused == 1
                              ? tr("Nothing is decoding: %d fitted decoder was refused.")
                              : tr("Nothing is decoding: %d fitted decoders were refused."),
                          c.refused);
            s = buf;
        }
        s += tr(" It is on the disk already, so there is nothing to fetch: the Fitted "
                "modules window letters it REFUSED and prints the host's own reason, "
                "verbatim.");
        return s;
    }
    if (c.idle > 0) {
        // NOT A FAULT, AND SAID TO BE NONE (0.99.73). The decoder is fitted and set to start
        // when it is used; nothing is using it, so it is not running. The remedy is a window,
        // not a download and not a repair.
        std::string s;
        if (c.idle == 1 && !c.idleName.empty()) {
            cascade::core::formatUtf8(buf,
                          tr("Nothing is decoding: \"%s\" carries a decoder and it is idle."),
                          c.idleName.c_str());
            s = buf;
        } else {
            cascade::core::formatUtf8(buf,
                          c.idle == 1 ? tr("Nothing is decoding: %d fitted decoder is idle.")
                                      : tr("Nothing is decoding: %d fitted decoders are idle."),
                          c.idle);
            s = buf;
        }
        s += tr(" An idle decoder is not in use, so it is not running, and that is not a fault: "
                "it starts by itself when you open the Decoder output window or its own "
                "window, and the Fitted modules window letters it IDLE with a START key.");
        return s;
    }
    if (c.live > 0) {
        // THE RUNNER'S LIST IS BUILT, NOT OBSERVED. PluginRunner::status() is
        // filled only by rebuild(), so a fitted decoder that is loaded, not
        // stopped and absent from that list means the list predates the module.
        // Nothing is wrong with the module and nothing needs fetching.
        return tr("Nothing is decoding: a fitted decoder is not in the receiver's decoder "
                  "list. That list is built when the receiver's source or rate changes and "
                  "after a rescan of the plugin folder, so nothing here needs fetching.");
    }
    std::string s =
        tr("No fitted module carries a decoder of any kind, so there is nothing here to "
           "decode with. The Plugin store row above is where one is fitted from.");
    appendUnreadClause(s, c.unread);
    return s;
}

}  // namespace cascade::gui
