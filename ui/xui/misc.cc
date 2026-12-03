//
// xemu User Interface
//
// Copyright (C) 2026 Matt Borgerson
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.
//
#include "misc.hh"
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_platform_defines.h>
#include <filesystem>
#include <string>
#include <vector>
#include <glib/gstdio.h>
#include "../xemu-input.h"

static void RunOnMainThread(std::function<void()> &&func)
{
    auto p = new std::function<void()>(std::move(func));
    if (!SDL_RunOnMainThread(
            [](void *userdata) {
                std::unique_ptr<std::function<void()>> f(
                    static_cast<std::function<void()> *>(userdata));
                xemu_main_loop_lock();
                (*f)();
                xemu_main_loop_unlock();
            },
            p, false)) {
        delete p;
    }
}

static void FileDialogCallbackWrapper(void *userdata,
                                      const char *const *filelist, int filter)
{
    std::unique_ptr<FileDialogCallback> callback(
        static_cast<FileDialogCallback *>(userdata));
    if (filelist && filelist[0]) {
        std::string path = filelist[0];
        RunOnMainThread([callback = std::move(*callback),
                         path = std::move(path)]() { callback(path.c_str()); });
    }
}

#ifdef XEMU_UWP
/* The browser picks inside the menu's frame (xemu_hud_update), on the main thread with xemu's main loop lock
 * already held. Handing the choice to RunOnMainThread there ran it at once (SDL_RunOnMainThread on the main thread
 * does not queue) and took that lock a second time: xemu froze for good the moment a file was picked (RobotsWake
 * 11-25: a memory unit image). The choice now waits for the start of the next frame, where the lock is held. */
static std::vector<std::function<void()>> g_uwp_picked;
static FileDialogCallback UwpOnMainThread(FileDialogCallback callback)
{
    return [callback = std::move(callback)](const char *path) {
        std::string p = path;
        g_uwp_picked.push_back([callback, p]() { callback(p.c_str()); });
    };
}

void UwpRunPickedFiles(void)
{
    if (g_uwp_picked.empty()) {
        return;
    }
    std::vector<std::function<void()>> now = std::move(g_uwp_picked);
    g_uwp_picked.clear();
    for (auto &f : now) {
        f();
    }
}

/* Game Vault test hook (only with test-links.txt beside the log): gv_pick.txt there holds "old:<file>" or
 * "new:<file>" and puts that memory unit image in controller 1's slot A the way the menu's Image button does, the
 * old way (the freeze) or the new one. Called inside the frame, lock held, as the browser is. */
void UwpTestPick(void)
{
    static Uint64 checked;
    if (SDL_GetTicks() - checked < 1000) {
        return;
    }
    checked = SDL_GetTicks();
    char *pref = SDL_GetPrefPath("xemu", "xemu");
    if (!pref) {
        return;
    }
    std::string file = std::string(pref) + "gv_pick.txt";
    SDL_free(pref);
    gchar *text = NULL;
    if (!g_file_get_contents(file.c_str(), &text, NULL, NULL)) {
        return;
    }
    g_remove(file.c_str());
    std::string links = file.substr(0, file.size() - strlen("gv_pick.txt")) + "test-links.txt";
    if (!g_file_test(links.c_str(), G_FILE_TEST_EXISTS)) {
        g_free(text);
        return;
    }
    g_strstrip(text);
    std::string t = text;
    g_free(text);
    bool old_way = t.rfind("old:", 0) == 0;
    if (t.size() < 5) {
        return;
    }
    std::string path = t.substr(4);
    fprintf(stderr, "Game Vault: gv_pick.txt: %s way, %s\n", old_way ? "old" : "new", path.c_str());
    int port = -1;   /* the first controller in; slot A set to Memory Unit as the menu's drop-down does */
    for (int i = 0; i < 4 && port < 0; i++) {
        if (xemu_input_get_bound(i)) {
            port = i;
        }
    }
    if (port < 0) {
        fprintf(stderr, "Game Vault: gv_pick.txt: no controller in\n");
        return;
    }
    ControllerState *c = xemu_input_get_bound(port);
    if (c->peripheral_types[0] != PERIPHERAL_XMU) {
        g_free(c->peripherals[0]);
        c->peripheral_types[0] = PERIPHERAL_XMU;
        c->peripherals[0] = g_malloc0(sizeof(XmuState));
    }
    FileDialogCallback cb = [port](const char *p) {
        bool ok = xemu_input_bind_xmu(port, 0, p, false);
        fprintf(stderr, "Game Vault: gv_pick.txt: memory unit %s (port %d)\n", ok ? "in" : "not in", port + 1);
    };
    if (old_way) {
        RunOnMainThread([cb, path]() { cb(path.c_str()); });
    } else {
        UwpOnMainThread(cb)(path.c_str());
    }
}
#endif

// Workaround SDL3 default_location handling:
// - Linux: only supports folder paths, not file paths as documented
// - Windows/macOS: directories need trailing separator for proper display
static std::string NormalizeDefaultLocation(const char *default_location)
{
    if (!default_location || !*default_location) {
        return {};
    }

    try {
        std::filesystem::path path(default_location);
#if defined(SDL_PLATFORM_LINUX)
        if (std::filesystem::is_regular_file(path)) {
            return path.parent_path().string();
        }
#elif defined(SDL_PLATFORM_WINDOWS) || defined(SDL_PLATFORM_MACOS)
        if (std::filesystem::is_directory(path)) {
            return (path / "").string();
        }
        // Prevent a crash in SDL3 file dialog
        if (!std::filesystem::exists(path)) {
            return {};
        }
#endif
    } catch (...) {
        // Fall through to return original path
    }
    return default_location;
}

void ShowOpenFileDialog(const SDL_DialogFileFilter *filters, int nfilters,
                        const char *default_location,
                        FileDialogCallback callback)
{
#ifdef XEMU_UWP
    UwpFileBrowserOpen(UwpFileBrowserMode::Open, filters, nfilters, default_location, UwpOnMainThread(callback));
    return;
#endif
    auto *cb = new FileDialogCallback(std::move(callback));
    std::string normalized = NormalizeDefaultLocation(default_location);
    SDL_ShowOpenFileDialog(FileDialogCallbackWrapper, cb, xemu_get_window(),
                           filters, nfilters,
                           normalized.empty() ? nullptr : normalized.c_str(),
                           false);
}

void ShowSaveFileDialog(const SDL_DialogFileFilter *filters, int nfilters,
                        const char *default_location,
                        FileDialogCallback callback)
{
#ifdef XEMU_UWP
    UwpFileBrowserOpen(UwpFileBrowserMode::Save, filters, nfilters, default_location, UwpOnMainThread(callback));
    return;
#endif
    auto *cb = new FileDialogCallback(std::move(callback));
    SDL_ShowSaveFileDialog(FileDialogCallbackWrapper, cb, xemu_get_window(),
                           filters, nfilters, default_location);
}

void ShowOpenFolderDialog(const char *default_location,
                          FileDialogCallback callback)
{
#ifdef XEMU_UWP
    UwpFileBrowserOpen(UwpFileBrowserMode::Folder, nullptr, 0, default_location, UwpOnMainThread(callback));
    return;
#endif
    auto *cb = new FileDialogCallback(std::move(callback));
    SDL_ShowOpenFolderDialog(FileDialogCallbackWrapper, cb,
                             xemu_get_window(), default_location, false);
}
