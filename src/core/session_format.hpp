// session_format.hpp - SESSIONS: what a recorded session holds on disk (0.99.121, lane RB1; a tester's request of 14 Dec 2026).
//
// A SESSION is one folder, <recordings>/sessions/<UTC yyyymmdd_hhmmss>/, with
//   * the SOUND of every open radio that makes sound: one series of WAV chunk files per radio (48 kHz, mono, 16-bit), named radioN_<start ms>.wav,
//   * the MAP OBJECTS of every running track source (ADS-B aircraft, ships, APRS stations ...): time-stamped lines of JSON in chunk files, map_<start ms>.jsonl,
//   * one small manifest, session.json: the format number, the start time, each chunk with its start time and first sample number, the radios and the plugins that
//     supplied objects, the stretches that were dropped because a disk could not keep up, and why a recording stopped when it stopped on its own.
// ONE CLOCK FOR EVERYTHING: the host's time (UTC, milliseconds since 1970) at the sound tap. A map record and a sound sample that carry the same time were heard together.
// THE CHUNK LENGTH IS ONE MINUTE for both kinds (a chunk is shorter when it was cut: a stop, a Save, a dropped stretch).
//
// THE BUFFER ("keep the last N minutes", the dash camera) is the same thing in a folder of its own, <recordings>/sessions/.buffer/, whose oldest chunks are deleted as the
// length is reached. Save moves the whole folder to a session folder of its own name; nothing is re-encoded.
//
// SESSIONS WRITTEN BY THIS VERSION ARE READABLE BY LATER ONES: the manifest's "format" is 1; a later reader keeps reading format 1 whatever it adds, and a reader refuses (says
// so in words, touches nothing) a manifest whose format is higher than it knows. Unknown keys are ignored, both ways.
//
// THE ONE FUNCTION THAT WRITES WHAT THE HOST HOLDS PER OBJECT is trackToLine() (and its inverse trackFromLine()) in session_format.cpp. A value added to the host's track data
// (lane VR1: vertical rate and the selected values) is added in those two functions and nowhere else.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/plugin_ui_data.hpp"

namespace cascade::core::session {

inline constexpr int kFormatVersion = 1;
inline constexpr double kRateHz = 48000.0;                       // the sound tap's rate: the receiver's final mono sound
inline constexpr std::uint64_t kChunkFrames = 2880000;            // one minute of sound
inline constexpr std::int64_t kChunkMs = 60000;                   // one minute of map records
inline constexpr std::uint64_t kMinFreeBytes = 2ull * 1024ull * 1024ull * 1024ull;   // a recording or the buffer stops, cleanly, when the drive has less free space than this (2 GiB)
inline constexpr int kBufferMinutesMin = 5;
inline constexpr int kBufferMinutesMax = 60;
inline constexpr int kBufferMinutesDefault = 15;
inline constexpr const char* kManifestName = "session.json";
inline constexpr const char* kBufferFolder = ".buffer";
inline constexpr const char* kSessionsFolder = "sessions";

// Why a recording ended on its own. None while it runs or when the user stopped it.
enum class StopReason { None = 0, LowDisk = 1, DiskError = 2 };
const char* stopReasonWord(StopReason r);   // "", "low_disk", "disk_error"

struct ChunkInfo {
    bool sound = true;                 // false: map records
    int radio = 0;                     // sound: the radio's number from 1
    std::string file;                  // the file's name inside the folder: never a path
    std::int64_t startMs = 0;          // UTC ms of the first sample / the start of the record window
    std::int64_t endMs = 0;            // sound: startMs + frames at 48 kHz; map: the end of the record window (set at close)
    std::uint64_t firstSample = 0;     // sound: the sample number of the first frame, counted from the first frame the tap offered in this series (a dropped stretch counts)
    std::uint64_t frames = 0;          // sound: frames in the file
    std::uint64_t records = 0;         // map: lines in the file
    bool closed = false;               // false: the writer was still on it (a chunk found open after a crash is closed by the recovery from the file's size)
};
struct GapInfo {
    int radio = 0;
    std::int64_t atMs = 0;
    std::uint64_t frames = 0;          // frames of sound that never reached the file
};
struct Manifest {
    int format = kFormatVersion;
    std::string kind = "session";      // "session" | "buffer"
    std::int64_t startMs = 0;
    std::int64_t endMs = 0;            // 0 while it runs
    std::vector<int> radios;           // radios that have sound chunks
    std::vector<std::string> plugins;  // plugins that supplied objects
    std::vector<ChunkInfo> chunks;
    std::vector<GapInfo> gaps;
    std::string stopReason;            // stopReasonWord
};

std::string manifestToJson(const Manifest& m);
// False with a plain English sentence (a developer's, not shown as it is) for text that is not a manifest or whose format is newer than this reader.
bool manifestFromJson(const std::string& text, Manifest& out, std::string& error);

// THE MAP RECORD. One line of JSON, no newline: the host's time of the record (UTC ms), the plugin that said it, and every value the host holds for the object.
struct TrackRec {
    std::int64_t tMs = 0;
    HostTrack track;
};
std::string trackToLine(std::int64_t tMs, const HostTrack& t);
bool trackFromLine(const std::string& line, TrackRec& out);
// The key that tells one object from another across records: plugin, kind, id.
std::string trackKey(const HostTrack& t);

// "20261214_153000" for a UTC time in ms.
std::string folderNameFor(std::int64_t startMs);
// The chunk file names: radio1_<start ms>.wav and map_<start ms>.jsonl.
std::string soundFileName(int radio, std::int64_t startMs);
std::string mapFileName(std::int64_t startMs);

// A kept session as the list shows it.
struct Summary {
    std::string id;                    // the folder's name
    std::string folder;                // the full path
    std::int64_t startMs = 0;
    std::int64_t lengthMs = 0;
    std::vector<int> radios;
    std::uint64_t objects = 0;         // map records
    bool ok = false;                   // the manifest was read
    std::string note;                  // why not, when it was not
};
// The sessions in <recordings>/sessions (not the buffer), newest first. A folder with no readable manifest is listed with ok = false; nothing is ever touched.
std::vector<Summary> listSessions(const std::string& recordingsDir);
bool summaryOf(const std::string& folder, Summary& out);

// The part of the manifest a chunk file's size can restore after a crash: frames for a WAV (size minus the 44-byte header, over two), lines for a map file.
bool recoverChunk(const std::string& folder, ChunkInfo& c);

}  // namespace cascade::core::session
