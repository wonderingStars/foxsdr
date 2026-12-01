// See run_mark.hpp for what this record is, what a line of it means and what it never does.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/run_mark.hpp"

#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

#include "core/config_writer.hpp"

namespace cascade::core::runmark {

namespace {

constexpr const char* kHead = "foxsdr-run 1";
// A whole record is six short lines: anything longer is not one.
constexpr std::size_t kMaxBytes = 4096;

// THE ONE WRITE, on the writer's worker. The text's first character says which: 'T' starts the file afresh, 'A' appends. Appending is what keeps a
// write that finishes late from putting an older state over a newer one.
bool writeRecord(const std::string& path, const std::string& text, std::string& error) {
    if (text.empty()) { return true; }
    const std::ios::openmode mode = std::ios::binary | (text[0] == 'T' ? std::ios::trunc : std::ios::app);
    std::ofstream f(std::filesystem::path(path), mode);
    if (f) {
        f.write(text.data() + 1, static_cast<std::streamsize>(text.size() - 1));
        f.flush();
    }
    if (!f) {
        error = "the run record could not be written";
        return false;
    }
    return true;
}

}  // namespace

std::string pathFor(const std::string& configPath) { return configPath.empty() ? std::string() : configPath + ".run"; }

const char* wordText(Word w) {
    switch (w) {
        case Word::QuitAsked: return "quit-asked";
        case Word::Clean: return "clean";
        case Word::SaveBound: return "save-bound";
        case Word::QuitBound: return "quit-bound";
        case Word::SessionEnding: return "session-ending";
    }
    return "";
}

State read(const std::string& path, std::uint64_t started) {
    State s;
    if (path.empty() || started == 0) { return s; }
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) { return s; }
    std::string text(kMaxBytes, '\0');
    in.read(&text[0], static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(in.gcount()));
    std::istringstream lines(text);
    std::string line;
    if (!std::getline(lines, line) || line != kHead) { return s; }
    const std::string mine = std::to_string(started) + " ";
    while (std::getline(lines, line)) {
        if (line.compare(0, mine.size(), mine) != 0) { continue; }   // another run's line
        const std::string word = line.substr(mine.size());
        if (word == wordText(Word::QuitAsked)) { s.quitAsked = true; }
        if (word == wordText(Word::Clean)) { s.clean = true; }
        if (word == wordText(Word::SaveBound)) { s.saveBound = true; }
        if (word == wordText(Word::QuitBound)) { s.quitBound = true; }
        if (word == wordText(Word::SessionEnding)) { s.sessionEnding = true; }
    }
    return s;
}

struct Writer::Impl {
    mutable std::mutex m;
    cascade::gui::ConfigWriter writer;
    std::string path;
    std::uint64_t started = 0;
    unsigned noted = 0;   // one bit a Word
    bool armed = false;

    // Under `m`, so at most one write is ever asked for at a time: nothing is coalesced away.
    bool put(const std::string& text, std::chrono::milliseconds wait) {
        writer.requestAsync(path, text);
        return writer.finishOrAbandon(wait) && writer.lastOk();
    }
};

Writer::Writer() : p_(std::make_unique<Impl>()) { p_->writer.bind(&writeRecord); }
Writer::~Writer() = default;

bool Writer::arm(const std::string& path, std::uint64_t started) {
    std::lock_guard<std::mutex> lk(p_->m);
    p_->noted = 0;
    p_->armed = !path.empty() && started != 0;
    if (!p_->armed) { return false; }
    p_->path = path;
    p_->started = started;
    return p_->put(std::string("T") + kHead + "\n", kMarkBound);
}

void Writer::disarm() {
    std::lock_guard<std::mutex> lk(p_->m);
    p_->armed = false;
}

bool Writer::armed() const {
    std::lock_guard<std::mutex> lk(p_->m);
    return p_->armed;
}

bool Writer::note(Word w, std::chrono::milliseconds wait) {
    std::lock_guard<std::mutex> lk(p_->m);
    if (!p_->armed) { return false; }
    const unsigned bit = 1u << static_cast<unsigned>(w);
    if ((p_->noted & bit) != 0u) { return true; }
    p_->noted |= bit;
    return p_->put("A" + std::to_string(p_->started) + " " + wordText(w) + "\n", wait);
}

Writer& Writer::global() {
    static Writer w;
    return w;
}

}  // namespace cascade::core::runmark
