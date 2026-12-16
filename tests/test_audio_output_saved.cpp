// The chosen sound output is remembered (0.99.122). Through the real service: the AUDIO_DEVICE command, the real save, a real load in a new service.
// The list of outputs is a stand-in and FOXSDR_CI_NULL_AUDIO=1 makes the sink silent: no sound device is opened.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/app_commands.hpp"
#include "core/diag_log.hpp"
#include "core/sys_bundle.hpp"
#include "engine/engine.hpp"
#include "engine/engine_service.hpp"
#include "engine/window_service_options.hpp"
#include "foxsdr_api.h"
#include "sink/audio_out.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
using cascade::sink::AudioDevice;
using nlohmann::json;

namespace {

// Indexes no real list is asked about: the stand-in list is the only one the sink consults while it is set.
const AudioDevice kMapper{10, "Microsoft Sound Mapper - Output", false, 1, true};
const AudioDevice kDefault{11, "Stand-in Speakers (USB)", true, 1, false};
const AudioDevice kPhonesOld{12, "Stand-in Headphones Zebra", false, 1, false};
const AudioDevice kPhonesNew{13, "Stand-in Headphones Zebra", false, 2, false};
const AudioDevice kPhonesTwin{14, "Stand-in Headphones Zebra", false, 2, false};

std::vector<AudioDevice> g_list;
void standIn(std::vector<AudioDevice> list) {
    g_list = std::move(list);
    cascade::sink::AudioOut::setOutputListForTest(&g_list);
}

}  // namespace

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static bool choose(Engine& e, int index) {
        return e.applyCommand(cascade::core::cmd::makeInt(FOXAPI_OP_AUDIO_DEVICE, index)).status == FOXAPI_OK;
    }
    static int opened(Engine& e) { return e.receivers_[0]->pipeline_.audio().openedDeviceRequested(); }
    static void passes(Engine& e) {
        for (int i = 0; i < 5; ++i) { e.pollAudioOpen(); }
    }
    static std::string note(Engine& e) { return e.receivers_[0]->audioHealthNote_; }
};
}  // namespace cascade::gui
using Access = cascade::gui::AppWindowTestAccess;

namespace {

// The service as the window program builds it for a real session (no --frames): persistent on `path`, restored, its passes stepped by hand.
cascade::engine::ServiceOptions session(const std::string& path) {
    cascade::engine::WindowServiceRun run;
    run.configPath = path;
    run.frames = -1;
    return cascade::engine::windowServiceOptions(run);
}
struct Run {
    cascade::engine::EngineService service;
    explicit Run(const std::string& path) : service(session(path)) {
        (void)service.restore();
        Access::passes(e());
    }
    cascade::engine::Engine& e() { return service.engine(); }
    void quit() { service.stop(); }
};

json fileAt(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return in ? json::parse(in, nullptr, false) : json();
}
std::string field(const json& j, const char* key) { return j.is_object() && j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : std::string("(absent)"); }

fs::path g_dir;
std::string freshPath(const char* name) {
    const fs::path d = g_dir / name;
    fs::remove_all(d);
    fs::create_directories(d);
    return (d / "config.json").string();
}

bool logNames(const char* needle) {
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find(needle) != std::string::npos) { return true; }
    }
    return false;
}

void testChosenComesBack() {
    std::printf("  S1 a chosen output is saved by name and interface, and used at the next start\n");
    const std::string path = freshPath("chosen");
    standIn({kMapper, kDefault, kPhonesOld, kPhonesNew});
    {
        Run r(path);
        CHECK(Access::opened(r.e()) == -1);
        CHECK(Access::choose(r.e(), kPhonesNew.index));
        Access::passes(r.e());
        CHECK(Access::opened(r.e()) == kPhonesNew.index);
        r.quit();
    }
    const json j = fileAt(path);
    CHECK(field(j, "audioOutputName") == "Stand-in Headphones Zebra");
    CHECK(field(j, "audioOutputInterface") == "wasapi");
    {   // the settings export (and so the profiles, which are made by it) carries the choice like the other sound settings
        cascade::core::sys::ExportReport report;
        const std::string bundle = cascade::core::sys::exportBundle({{"config.json", j.dump()}}, cascade::core::sys::ExportOptions{}, report);
        const cascade::core::sys::ImportResult in = cascade::core::sys::parseBundle(bundle);
        CHECK(in.files.size() == 1 && field(json::parse(in.files[0].bytes, nullptr, false), "audioOutputName") == "Stand-in Headphones Zebra");
        CHECK(in.files.size() == 1 && field(json::parse(in.files[0].bytes, nullptr, false), "audioOutputInterface") == "wasapi");
    }
    // The numbers have moved since: it is found by its name and interface.
    AudioDevice moved = kPhonesNew;
    moved.index = 21;
    AudioDevice twin = kPhonesTwin;
    twin.index = 22;
    standIn({kMapper, kDefault, kPhonesOld, moved, twin});   // two of the same name and interface: the first
    {
        Run r(path);
        CHECK(Access::opened(r.e()) == 21);
        r.quit();
    }
    CHECK(!logNames("Zebra"));   // the log goes out with reports: no device name in it
}

void testUnpluggedStaysSaved() {
    std::printf("  S2 a saved output that is not there: the Windows default, no error, and the choice stays\n");
    const std::string path = freshPath("gone");
    standIn({kMapper, kDefault, kPhonesOld});
    {
        Run r(path);
        CHECK(Access::choose(r.e(), kPhonesOld.index));
        r.quit();
    }
    CHECK(field(fileAt(path), "audioOutputInterface") == "mme");
    standIn({kMapper, kDefault});
    {
        Run r(path);
        CHECK(Access::opened(r.e()) == -1);
        CHECK(Access::note(r.e()).empty());
        r.quit();
    }
    CHECK(field(fileAt(path), "audioOutputName") == "Stand-in Headphones Zebra");
    standIn({kMapper, kDefault, kPhonesNew});   // the same name through the other interface is not it
    {
        Run r(path);
        CHECK(Access::opened(r.e()) == -1);
        r.quit();
    }
}

void testTheDefaultIsNoChoice() {
    std::printf("  S3 \"Windows default\" (the Sound Mapper, which the setup's default row chooses) is saved as no choice\n");
    for (const int pick : {kMapper.index}) {
        const std::string path = freshPath("default");
        standIn({kMapper, kDefault, kPhonesOld});
        {
            Run r(path);
            CHECK(Access::choose(r.e(), kPhonesOld.index));
            CHECK(Access::choose(r.e(), pick));   // back to the default: the earlier choice is forgotten
            r.quit();
        }
        CHECK(field(fileAt(path), "audioOutputName") == "");
        {
            Run r(path);
            CHECK(Access::opened(r.e()) == -1);
            r.quit();
        }
    }
}

void testADeviceByNameIsAChoice() {
    std::printf("  S3b the default device picked by its own name is a choice: it is that device that was asked for\n");
    const std::string path = freshPath("byname");
    standIn({kMapper, kDefault, kPhonesOld});
    {
        Run r(path);
        CHECK(Access::choose(r.e(), kDefault.index));
        r.quit();
    }
    CHECK(field(fileAt(path), "audioOutputName") == "Stand-in Speakers (USB)");
    CHECK(field(fileAt(path), "audioOutputInterface") == "mme");
}

void testNoNameLeavesTheSettings() {
    std::printf("  S5 the device's name is in the settings file's own two fields and nowhere else a report is built from\n");
    const std::string path = freshPath("private");
    standIn({kMapper, kDefault, kPhonesNew});
    {
        Run r(path);
        CHECK(Access::choose(r.e(), kPhonesNew.index));
        Access::passes(r.e());
        r.quit();
    }
    json j = fileAt(path);
    CHECK(j.is_object());
    if (j.is_object()) {
        CHECK(j.dump().find("Zebra") != std::string::npos);   // (so that the next check looks for something that is there)
        j.erase("audioOutputName");
        CHECK(j.dump().find("Zebra") == std::string::npos);   // the usage record waiting to be sent is in this file too
    }
    CHECK(!logNames("Zebra"));
    // Every other file the runs wrote: diagnostics, fault and radio reports, the journal.
    int looked = 0;
    const char* local = std::getenv("LOCALAPPDATA");
    const char* roaming = std::getenv("APPDATA");
    for (const std::string& root : {g_dir.string(), std::string(local ? local : ""), std::string(roaming ? roaming : "")}) {
        if (root.empty() || !fs::exists(root)) { continue; }
        for (const fs::directory_entry& e : fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied)) {
            const std::string name = e.path().filename().string();
            if (!e.is_regular_file() || name.rfind("config", 0) == 0 || e.file_size() > 4000000) { continue; }
            std::ifstream in(e.path(), std::ios::binary);
            const std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            ++looked;
            CHECK(body.find("Zebra") == std::string::npos);
        }
    }
    std::printf("    %d other files looked at\n", looked);
}

void testAFileWithoutTheFields() {
    std::printf("  S4 a settings file without the fields: nobody's sound moves\n");
    const std::string path = freshPath("old");
    standIn({kMapper, kDefault, kPhonesOld});
    {
        Run r(path);
        r.quit();
    }
    json j = fileAt(path);
    CHECK(j.is_object());
    if (j.is_object()) {
        j.erase("audioOutputName");
        j.erase("audioOutputInterface");
        std::ofstream(path, std::ios::binary | std::ios::trunc) << j.dump(2);
    }
    {
        Run r(path);
        CHECK(Access::opened(r.e()) == -1);
        r.quit();
    }
    CHECK(field(fileAt(path), "audioOutputName") == "");
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    g_dir = fs::temp_directory_path() / "foxsdr_audio_output_saved";
    testChosenComesBack();
    testUnpluggedStaysSaved();
    testTheDefaultIsNoChoice();
    testADeviceByNameIsAChoice();
    testNoNameLeavesTheSettings();
    testAFileWithoutTheFields();
    cascade::sink::AudioOut::setOutputListForTest(nullptr);
    return testSummary("test_audio_output_saved");
}
