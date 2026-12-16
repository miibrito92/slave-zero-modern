// RecompLauncher support: a windowless setup step and a play mode (see setup.h and recomplauncher.json).
//
// RecompLauncher keeps every game in a folder of its own and never lets one write outside it, so the
// setup step copies the player's Slave Zero folder into that folder (--out, its {data}/game) and
// installs the renderer there; the player's own install is only read. Play starts the game from the
// copy. Without these arguments the launcher behaves exactly as before.
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include "platform.h"
#include "setup.h"

namespace {

const char* kMarker = "szmodern-setup.txt";  // written last: the copy is set up (prepare.done)

// The launcher is a windowed program, so write to the handle RecompLauncher gave us directly.
void Say(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof buf - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD w;
    if (h && h != INVALID_HANDLE_VALUE) WriteFile(h, buf, (DWORD)n, &w, nullptr);
#else
    std::fwrite(buf, 1, (size_t)n, stdout);
    std::fflush(stdout);
#endif
}

void Progress(double p, const char* text) { Say("progress %.3f %s", p, text); }

std::string ReadLine(const fs::path& p) {
    std::ifstream f(p);
    std::string line;
    std::getline(f, line);
    return line;
}

std::string Arg(const std::vector<std::string>& args, const char* name) {
    std::string pre = std::string(name) + "=";
    for (const auto& a : args)
        if (a.compare(0, pre.size(), pre) == 0) return a.substr(pre.size());
    return {};
}

bool Has(const std::vector<std::string>& args, const char* name) {
    for (const auto& a : args)
        if (a == name) return true;
    return false;
}

// Not part of the game: the player's screenshots and old crash reports stay in their own folder.
bool Skipped(const fs::path& rel) {
    std::string top = rel.begin()->u8string(), name = rel.filename().u8string();
    for (auto& c : top) c = (char)std::tolower((unsigned char)c);
    for (auto& c : name) c = (char)std::tolower((unsigned char)c);
    return top == "screenshots" || name.rfind("szmodern-crash.", 0) == 0 || name.rfind("szm_shot_", 0) == 0;
}

// Copies the game folder into a new folder, with progress from 0.05 to 0.85.
bool CopyGame(const fs::path& src, const fs::path& dst, std::string& err) {
    std::error_code ec;
    std::vector<std::pair<fs::path, uintmax_t>> files;
    uintmax_t total = 0;
    for (auto it = fs::recursive_directory_iterator(src, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        fs::path rel = it->path().lexically_relative(src);
        if (Skipped(rel)) {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec)) {
            uintmax_t size = it->file_size(ec);
            files.push_back({rel, size});
            total += size;
        }
    }
    if (ec) { err = "Could not read your Slave Zero folder: " + ec.message(); return false; }
    uintmax_t done = 0;
    int shown = -1;
    for (const auto& [rel, size] : files) {
        fs::create_directories((dst / rel).parent_path(), ec);
        if (ec || !fs::copy_file(src / rel, dst / rel, fs::copy_options::overwrite_existing, ec)) {
            err = "Could not copy " + rel.generic_u8string() + ": " + ec.message();
            return false;
        }
        done += size;
        int pct = total ? (int)(done * 100 / total) : 100;
        if (pct != shown) {
            shown = pct;
            char text[64];
            std::snprintf(text, sizeof text, "Copying the game (%d%%)", pct);
            Progress(0.05 + 0.8 * (total ? (double)done / (double)total : 1.0), text);
        }
    }
    return true;
}

bool IsGameFolder(const fs::path& dir) {
    std::error_code ec;
    return fs::is_regular_file(dir / "SlaveZero.exe", ec) && fs::is_directory(dir / "Scripts", ec) &&
           fs::is_regular_file(dir / "Data" / "textures.zip", ec);
}

int Prepare(const std::vector<std::string>& args) {
    fs::path out = fs::u8path(Arg(args, "--out"));
    std::string from = Arg(args, "--game");
    if (out.empty()) { Say("--prepare needs --out=<folder>"); return 2; }
    std::error_code ec;
    fs::path part = out;
    part += ".part";
    fs::remove_all(part, ec);  // a copy cut short last time

    Progress(0.0, "Checking your copy");
    if (!fs::is_regular_file(out / "SlaveZero.exe", ec)) {
        if (from.empty()) {
            Say("The game's copy is gone. Pick your Slave Zero folder again.");
            return 3;
        }
        fs::path src = fs::u8path(from);
        if (!IsGameFolder(src)) {
            Say("wrong-input game That folder isn't a Slave Zero install: it has no SlaveZero.exe with its Data and "
                "Scripts folders. Pick the folder the GOG or Steam version is installed in.");
            return 4;
        }
        if (fs::equivalent(src, out, ec) || src.lexically_normal() == out.lexically_normal()) {
            Say("wrong-input game Pick your own Slave Zero install, not the one RecompLauncher set up.");
            return 4;
        }
        fs::create_directories(out.parent_path(), ec);
        std::string err;
        if (!CopyGame(src, part, err)) {
            fs::remove_all(part, ec);
            Say("%s", err.c_str());
            return 5;
        }
        fs::rename(part, out, ec);
        if (ec) { Say("Could not finish the copy: %s", ec.message().c_str()); return 5; }
    }

    const std::string id = RendererBuildId();
    if (ReadLine(out / kMarker) == id && RendererCurrent(out)) {
        Progress(1.0, "Already built");
        return 0;
    }
    fs::remove(out / kMarker, ec);  // a step cut short from here on never looks finished

    Progress(0.9, "Installing the modern renderer");
    std::string msg;
    if (!InstallRenderer(out, msg)) { Say("%s", msg.c_str()); return 6; }
    if (!msg.empty()) Say("%s", msg.c_str());
    Ini o;
    if (o.Load(out / "szOptions.ini")) {
        FixDataPaths(o, out, {});
        o.Save();
    }
    std::ofstream marker(out / kMarker, std::ios::trunc);
    marker << id << "\n";
    marker.close();
    if (!marker) { Say("Could not write %s", kMarker); return 6; }
    Progress(1.0, "Ready");
    return 0;
}

int Play(const std::vector<std::string>& args) {
    fs::path dir = fs::u8path(Arg(args, "--play"));
    std::error_code ec;
    if (!fs::is_regular_file(dir / "SlaveZero.exe", ec)) {
        Say("No game in %s: run the setup step again.", dir.u8string().c_str());
        return 3;
    }
    std::string msg;
    if (!RendererCurrent(dir) && !InstallRenderer(dir, msg)) { Say("%s", msg.c_str()); return 6; }
    Ini o;  // RecompLauncher can move the game's folder: point its data paths at where it is now
    if (o.Load(dir / "szOptions.ini")) {
        FixDataPaths(o, dir, {});
        o.Save();
    }
    LaunchOptions lo;
    lo.gameDir = dir;
    for (;;) {
        fs::remove(dir / "szmodern.restart", ec);
        fs::remove(dir / "szmodern.launcher", ec);
        std::string err;
        if (!platform::Launch(lo, err)) { Say("Could not start Slave Zero: %s", err.c_str()); return 7; }
        while (platform::GameRunning()) std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (!fs::remove(dir / "szmodern.restart", ec)) break;  // the in-game menu's Restart game
    }
    fs::remove(dir / "szmodern.launcher", ec);
    return 0;
}

}  // namespace

bool RunRecompMode(const std::vector<std::string>& args, int& code) {
    if (Has(args, "--prepare")) { code = Prepare(args); return true; }
    if (!Arg(args, "--play").empty()) { code = Play(args); return true; }
    return false;
}
