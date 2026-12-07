// file_read.hpp - reading a whole file in a way a bad file cannot end the program (0.99.65).
//
// WHAT WENT WRONG. A loader read its file through a stream - `json::parse(std::ifstream&)`, or
// `std::string((std::istreambuf_iterator<char>(f)), {})`. Both read the stream's BUFFER directly,
// past the stream's own error handling, so when the buffer's read fails (libstdc++'s filebuf throws
// `std::ios_base::failure` from underflow) the exception goes straight out of the loader. On
// Linux, opening a DIRECTORY with an ifstream succeeds and the read then fails - "basic_filebuf::
// underflow error reading the file: Is a directory" - so a folder where config.json, bookmarks.json,
// markers.json or a band plan should be ended the program with an uncaught exception (found by
// tests/test_failure_files.cpp on Linux). On Windows the open fails and nothing throws. The same
// exception comes from a real read error on a disk that is failing (EIO).
//
// THE RULE. A file is read with readTextFile: a directory is answered IsDirectory, a file that will
// not open CannotOpen, and a read that fails - by an error return or by a throw from the buffer -
// ReadError. Never an exception. slurpStream is the reading loop: it uses istream::read, which turns
// a throwing buffer into badbit, and answers false when the stream went bad.
//
// A seam (setReadFaultHookForTest, null in every shipped build): for a path it returns true for, the
// read behaves as a buffer that throws - the platform-independent way to meet the failure the
// loaders had on Linux only.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_FILE_READ_HPP
#define CASCADE_CORE_FILE_READ_HPP

#include <filesystem>
#include <istream>
#include <system_error>
#include <string>

namespace cascade::core {

enum class ReadResult { Ok, IsDirectory, CannotOpen, ReadError };

// Reads the rest of `in` into `out`. False when the stream went bad (an error, or a buffer that
// threw); `out` then holds what was read before. Never throws.
bool slurpStream(std::istream& in, std::string& out);

// Reads the whole of `path` into `text` (cleared first). Never throws.
ReadResult readTextFile(const std::filesystem::path& path, std::string& text);
inline ReadResult readTextFile(const std::string& path, std::string& text) {
    return readTextFile(std::filesystem::path(path), text);
}
inline ReadResult readTextFile(const char* path, std::string& text) {
    return readTextFile(std::filesystem::path(path), text);
}

// REPLACES `to` WITH `from` (a rename over an existing file), so that a reader that has `to` open does not refuse it. On Windows the ordinary rename
// (MoveFileEx, which std::filesystem::rename calls) is refused with "access denied" while ANY handle to the target is open, FILE_SHARE_DELETE or not
// (measured 2026-12-07: MoveFileEx refuses; ReplaceFile and a rename with POSIX semantics succeed when the other handle shares delete, and all of them are
// refused when it does not). So this makes the rename with POSIX semantics (SetFileInformationByHandle, FileRenameInfoEx): atomic, and the reader keeps the old
// file's bytes. A holder that does not share delete (a scanner, a second program) still refuses it, with the system's error code in `ec`, for the caller to try
// again. Where the call is not supported (an old Windows, a file system without it) and elsewhere, it is std::filesystem::rename. Never throws.
void replaceFile(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) noexcept;

// Whether a replaceFile refused with `ec` may succeed if tried again: a hold by another handle (Windows: ERROR_ACCESS_DENIED 5, ERROR_SHARING_VIOLATION 32,
// ERROR_LOCK_VIOLATION 33, ERROR_USER_MAPPED_FILE 1224). Anything else (a missing folder, a full disk) is not going to change in a second. Never elsewhere.
bool replaceMayClear(const std::error_code& ec) noexcept;

// Tests only: a path this returns true for is read as a buffer that throws, as a failing disk's
// is. Pass nullptr to remove it.
using ReadFaultHook = bool (*)(const std::string& path);
void setReadFaultHookForTest(ReadFaultHook hook);

}  // namespace cascade::core

#endif  // CASCADE_CORE_FILE_READ_HPP
