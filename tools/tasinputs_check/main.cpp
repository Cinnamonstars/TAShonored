// TasInputsCheck: tests the input editor's file model (src/dll/tasinputs_edit.cpp) on real
// recordings, outside the game. For every .tasinputs file under the folder given (default
// %LOCALAPPDATA%\TAShonored\replays) it checks:
//   1. round trip: read and written back unedited, it's the same bytes;
//   2. key reads: each key's held state from the events agrees with its GetKeyState answers in
//      the "keys" lines (held bit, and the toggle bit flipping on each press);
//   3. edit and undo: holding a key on one frame and letting it go again, moving the mouse and
//      moving it back, and inserting frames and deleting them again all give the same bytes.
// Exit code 0 if everything passed.
#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include "tasinputs_edit.h"

namespace {

using tas::tasedit::Doc;

// A keyboard auto-repeat (a Repeat event of a key that isn't a mouse button) of `key` on frame f.
bool HasAutoRepeat(const Doc& doc, uint32_t f, const std::string& key) {
    if (tas::tasedit::IsMouseButton(key)) return false;
    for (const auto& t : doc.frames[f].events) {
        if (t.kind == 'K' && t.plain && t.name == key && t.event == 2) return true;
    }
    return false;
}

void FindRecordings(const std::wstring& dir, std::vector<std::wstring>& out) {
    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW((dir + L"\\*").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring name = found.cFileName;
        if (name == L"." || name == L"..") continue;
        std::wstring path = dir + L"\\" + name;
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            FindRecordings(path, out);
        } else if (name.size() > 10 && name.substr(name.size() - 10) == L".tasinputs") {
            out.push_back(path);
        }
    } while (FindNextFileW(search, &found));
    FindClose(search);
}

std::string ReadBytes(const std::wstring& path) {
    std::string bytes;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") || !f) return bytes;
    char buffer[65536];
    for (size_t got; (got = fread(buffer, 1, sizeof(buffer), f)) > 0;) bytes.append(buffer, got);
    fclose(f);
    return bytes;
}

// "" if equal, else where they first differ: the line in each.
std::string FirstDifference(const std::string& expected, const std::string& actual) {
    if (expected == actual) return {};
    size_t at = 0;
    while (at < expected.size() && at < actual.size() && expected[at] == actual[at]) ++at;
    auto lineAround = [at](const std::string& s) {
        size_t start = s.rfind('\n', at == 0 ? 0 : at - 1);
        start = start == std::string::npos ? 0 : start + 1;
        size_t end = s.find_first_of("\r\n", start);
        return s.substr(start, end == std::string::npos ? std::string::npos : end - start).substr(0, 150);
    };
    return "byte " + std::to_string(at) + "\n      file:    " + lineAround(expected) + "\n      written: " +
           lineAround(actual);
}

// Runs one edit-and-undo on a fresh copy of the file; prints and counts a failure.
template <class Edit>
bool Undoes(const std::wstring& path, const std::string& original, const char* what, Edit edit) {
    Doc doc;
    std::string error;
    if (!tas::tasedit::Load(path, doc, error)) return false;
    edit(doc);
    doc.firstEdited = -1;  // the undo leaves the events as they were; the edit= line isn't the point
    std::string difference = FirstDifference(original, tas::tasedit::Serialize(doc));
    if (difference.empty()) return true;
    printf("    edit and undo DIFFERS (%s): %s\n", what, difference.c_str());
    return false;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    // TasInputsCheck --hold <file> <key> <from> <to> <0|1> <out>: one edit, written to <out>, to
    // look at what an edit does to the file.
    if (argc == 8 && std::wstring(argv[1]) == L"--hold") {
        Doc doc;
        std::string error;
        if (!tas::tasedit::Load(argv[2], doc, error)) {
            printf("%s\n", error.c_str());
            return 2;
        }
        std::string key;
        for (const wchar_t* c = argv[3]; *c; ++c) key.push_back(static_cast<char>(*c));  // key names are ASCII
        int column = tas::tasedit::AddColumn(doc, key);
        tas::tasedit::SetHeld(doc, column, uint32_t(_wtoi(argv[4])), uint32_t(_wtoi(argv[5])), _wtoi(argv[6]) != 0);
        if (!tas::tasedit::Save(argv[7], doc, error)) {
            printf("%s\n", error.c_str());
            return 2;
        }
        tas::tasedit::KeyReadCheck reads = tas::tasedit::CheckKeyReads(doc);
        printf("written; first edited frame %d; key reads: %u disagree, %u toggle jumps\n%s", doc.firstEdited,
               reads.heldMismatches, reads.toggleJumps, reads.report.c_str());
        return 0;
    }
    std::wstring root;
    if (argc > 1) {
        root = argv[1];
    } else {
        wchar_t local[MAX_PATH];
        if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) return 2;
        root = std::wstring(local) + L"\\TAShonored\\replays";
    }
    std::vector<std::wstring> files;
    FindRecordings(root, files);
    printf("%zu recordings under %ls\n", files.size(), root.c_str());
    int failed = 0;
    for (const std::wstring& path : files) {
        std::string original = ReadBytes(path);
        Doc doc;
        std::string error;
        printf("%ls\n", path.substr(root.size() + 1).c_str());
        if (!tas::tasedit::Load(path, doc, error)) {
            printf("    can't read: %s\n", error.c_str());
            ++failed;
            continue;
        }
        bool ok = true;
        std::string difference = FirstDifference(original, tas::tasedit::Serialize(doc));
        if (!difference.empty()) {
            printf("    round trip DIFFERS: %s\n", difference.c_str());
            ok = false;
        }
        tas::tasedit::KeyReadCheck reads = tas::tasedit::CheckKeyReads(doc);
        if (reads.heldMismatches || reads.toggleJumps) {
            printf("    key reads: %u frames disagree with the events, %u toggle jumps\n%s", reads.heldMismatches,
                   reads.toggleJumps, reads.report.c_str());
            // Reported, not failed: a take over leaves a frame or two like that in the file itself.
            // What must hold is that edits add none (below).
        }
        uint32_t n = uint32_t(doc.frames.size());
        for (size_t c = 0; c < doc.columns.size(); ++c) {
            for (uint32_t f : {n / 4, n / 2, n - n / 4 - 1}) {
                // Letting go of a key drops its keyboard auto-repeat on that frame (Windows stops
                // repeating a released key), and holding it again can't bring the repeat back. So
                // an edit and its undo aren't the same bytes there, by design: step past those.
                while (f + 1 < n && HasAutoRepeat(doc, f, doc.columns[c])) ++f;
                bool held = doc.held[c][f] != 0;
                std::string what = "hold " + doc.columns[c] + " at " + std::to_string(f);
                ok &= Undoes(path, original, what.c_str(), [&](Doc& d) {
                    tas::tasedit::SetHeld(d, int(c), f, f, !held);
                    tas::tasedit::SetHeld(d, int(c), f, f, held);
                });
            }
        }
        ok &= Undoes(path, original, "mouse", [&](Doc& d) {
            for (uint32_t f : {n / 3, n / 2}) {
                float x = tas::tasedit::MouseAxis(d, f, "MouseX");
                tas::tasedit::SetMouseAxis(d, f, "MouseX", x + 5.0f);
                tas::tasedit::SetMouseAxis(d, f, "MouseX", x);
            }
        });
        ok &= Undoes(path, original, "insert and delete in the middle", [&](Doc& d) {
            tas::tasedit::InsertFrames(d, n / 2, 7);
            tas::tasedit::DeleteFrames(d, n / 2, 7);
        });
        ok &= Undoes(path, original, "insert and delete at the start", [&](Doc& d) {
            tas::tasedit::InsertFrames(d, 0, 3);
            tas::tasedit::DeleteFrames(d, 0, 3);
        });
        // Real edits must keep the key reads consistent with the events (no new disagreements).
        auto consistent = [&](const char* what, auto edit) {
            Doc d;
            std::string e;
            if (!tas::tasedit::Load(path, d, e)) return false;
            edit(d);
            tas::tasedit::KeyReadCheck after = tas::tasedit::CheckKeyReads(d);
            // Text round trip of the edited file, too: what Save writes reads back the same.
            std::string written = tas::tasedit::Serialize(d);
            std::wstring temp = path + L".check-tmp";
            Doc again;
            bool same = tas::tasedit::Save(temp, d, e) && tas::tasedit::Load(temp, again, e) &&
                        tas::tasedit::Serialize(again) == written;
            DeleteFileW(temp.c_str());
            if (after.heldMismatches <= reads.heldMismatches && after.toggleJumps <= reads.toggleJumps && same) return true;
            printf("    after %s: %u held mismatches, %u toggle jumps%s\n%s", what, after.heldMismatches, after.toggleJumps,
                   same ? "" : ", and it doesn't read back the same", after.report.c_str());
            return false;
        };
        for (size_t c = 0; c < doc.columns.size(); ++c) {
            bool held = doc.held[c][n / 2] != 0;
            std::string what = "holding " + doc.columns[c] + " differently for 30 frames";
            ok &= consistent(what.c_str(), [&](Doc& d) { tas::tasedit::SetHeld(d, int(c), n / 2, n / 2 + 29, !held); });
        }
        ok &= consistent("deleting 50 frames", [&](Doc& d) { tas::tasedit::DeleteFrames(d, n / 3, 50); });
        ok &= consistent("inserting 50 frames", [&](Doc& d) { tas::tasedit::InsertFrames(d, n / 3, 50); });
        printf("    %u frames, %zu key columns: %s\n", n, doc.columns.size(), ok ? "ok" : "FAILED");
        if (!ok) ++failed;
    }
    printf("%d of %zu failed\n", failed, files.size());
    return failed ? 1 : 0;
}
