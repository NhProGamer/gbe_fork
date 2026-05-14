#include "steam_loader.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

#if defined(_WIN32)
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#else
  #include <dlfcn.h>
  #include <unistd.h>
  #include <limits.h>
#endif

namespace spacewar_bridge {

namespace {

#if defined(_WIN32)
void* dyn_open(const char* path)              { return (void*)LoadLibraryA(path); }
void  dyn_close(void* h)                      { if (h) FreeLibrary((HMODULE)h); }
void* dyn_sym(void* h, const char* name)      { return (void*)GetProcAddress((HMODULE)h, name); }
const char* default_lib_name()                { return "steam_api64.dll"; }
#else
void* dyn_open(const char* path)              { return dlopen(path, RTLD_NOW | RTLD_LOCAL); }
void  dyn_close(void* h)                      { if (h) dlclose(h); }
void* dyn_sym(void* h, const char* name)      { return dlsym(h, name); }
const char* default_lib_name()                { return "libsteam_api.so"; }
#endif

template <typename Fn>
bool resolve(void* h, const char* name, Fn& out)
{
    out = reinterpret_cast<Fn>(dyn_sym(h, name));
    return out != nullptr;
}

// Resolve a required symbol; on failure, append its name to `missing`.
template <typename Fn>
void require(void* h, const char* name, Fn& out, std::vector<const char*>& missing)
{
    if (!resolve(h, name, out)) missing.push_back(name);
}

// Try a list of symbol names in order, write the first match into `out`,
// return the name that resolved (or nullptr if none).
template <typename Fn>
const char* resolve_any(void* h, std::initializer_list<const char*> names, Fn& out)
{
    for (const char* n : names) {
        if (resolve(h, n, out)) return n;
    }
    return nullptr;
}

} // namespace

SteamRuntime::~SteamRuntime()
{
    shutdown();
    if (handle_) {
        dyn_close(handle_);
        handle_ = nullptr;
    }
}

bool SteamRuntime::load(std::string* err)
{
    std::vector<std::string> candidates;
    if (const char* env = std::getenv("SPACEWAR_BRIDGE_STEAM_API")) {
        candidates.emplace_back(env);
    }
    candidates.emplace_back(default_lib_name());

    std::string opened_path;
    for (const auto& path : candidates) {
        std::fprintf(stderr, "[bridge] dlopen \"%s\"...\n", path.c_str());
        handle_ = dyn_open(path.c_str());
        if (handle_) {
            opened_path = path;
            break;
        }
#if !defined(_WIN32)
        std::fprintf(stderr, "[bridge]   dlopen failed: %s\n", dlerror());
#endif
    }

    if (!handle_) {
        if (err) *err = std::string("could not load real steam_api library (tried ")
                        + (candidates.empty() ? "(none)" : candidates.front())
                        + ", set SPACEWAR_BRIDGE_STEAM_API to override)";
        return false;
    }
    std::fprintf(stderr, "[bridge] loaded \"%s\"\n", opened_path.c_str());

    std::vector<const char*> missing;
    require(handle_, "SteamAPI_Init",                              api_.Init,             missing);
    require(handle_, "SteamAPI_Shutdown",                          api_.Shutdown,         missing);
    require(handle_, "SteamAPI_RunCallbacks",                      api_.RunCallbacks,     missing);
    require(handle_, "SteamAPI_GetHSteamPipe",                     api_.GetHSteamPipe,    missing);
    require(handle_, "SteamAPI_GetHSteamUser",                     api_.GetHSteamUser,    missing);

    // Accessor versions vary between SDK releases. Try newest → oldest.
    const char* su = resolve_any(handle_,
        {"SteamAPI_SteamUser_v023", "SteamAPI_SteamUser_v022", "SteamAPI_SteamUser_v021", "SteamAPI_SteamUser_v020"},
        api_.SteamUser);
    if (!su) missing.push_back("SteamAPI_SteamUser_v0XX");
    else std::fprintf(stderr, "[bridge] using %s\n", su);

    const char* sf = resolve_any(handle_,
        {"SteamAPI_SteamFriends_v018", "SteamAPI_SteamFriends_v017"},
        api_.SteamFriends);
    if (!sf) missing.push_back("SteamAPI_SteamFriends_v0XX");
    else std::fprintf(stderr, "[bridge] using %s\n", sf);

    require(handle_, "SteamAPI_ISteamUser_GetSteamID",              api_.User_GetSteamID,             missing);
    require(handle_, "SteamAPI_ISteamFriends_GetPersonaName",       api_.Friends_GetPersonaName,      missing);
    require(handle_, "SteamAPI_ISteamFriends_GetFriendCount",       api_.Friends_GetFriendCount,      missing);
    require(handle_, "SteamAPI_ISteamFriends_GetFriendByIndex",     api_.Friends_GetFriendByIndex,    missing);
    require(handle_, "SteamAPI_ISteamFriends_GetFriendPersonaName", api_.Friends_GetFriendPersonaName, missing);
    require(handle_, "SteamAPI_ISteamFriends_GetFriendPersonaState", api_.Friends_GetFriendPersonaState, missing);
    require(handle_, "SteamAPI_ISteamFriends_GetFriendGamePlayed",  api_.Friends_GetFriendGamePlayed, missing);
    require(handle_, "SteamAPI_ISteamFriends_InviteUserToGame",     api_.Friends_InviteUserToGame,    missing);

    // Manual dispatch: optional. Some older SDKs don't ship it; when missing we
    // fall back to SteamAPI_RunCallbacks and lose the ability to receive
    // callbacks like GameRichPresenceJoinRequested_t (Phase 3 feature).
    resolve(handle_, "SteamAPI_ManualDispatch_Init",             api_.ManualDispatch_Init);
    resolve(handle_, "SteamAPI_ManualDispatch_RunFrame",         api_.ManualDispatch_RunFrame);
    resolve(handle_, "SteamAPI_ManualDispatch_GetNextCallback",  api_.ManualDispatch_GetNextCallback);
    resolve(handle_, "SteamAPI_ManualDispatch_FreeLastCallback", api_.ManualDispatch_FreeLastCallback);
    const bool have_manual_dispatch =
        api_.ManualDispatch_Init && api_.ManualDispatch_RunFrame &&
        api_.ManualDispatch_GetNextCallback && api_.ManualDispatch_FreeLastCallback;
    std::fprintf(stderr, "[bridge] manual dispatch: %s\n",
                 have_manual_dispatch ? "available" : "NOT available (Phase 3 push disabled)");

    if (!missing.empty()) {
        std::string msg = "missing required entry points:";
        for (const char* n : missing) { msg += "\n  - "; msg += n; }
        if (err) *err = msg;
        dyn_close(handle_);
        handle_ = nullptr;
        return false;
    }

    return true;
}

bool SteamRuntime::write_appid_file(uint32_t appid, std::string* err) const
{
    std::ofstream f("steam_appid.txt", std::ios::trunc);
    if (!f) {
        if (err) *err = "could not write steam_appid.txt in current directory";
        return false;
    }
    f << appid;
    return true;
}

bool SteamRuntime::init(std::string* err)
{
    if (!api_.Init) {
        if (err) *err = "steam runtime not loaded";
        return false;
    }
    if (!api_.Init()) {
        if (err) *err = "SteamAPI_Init returned false (Steam not running, or appid not owned)";
        return false;
    }
    initialized_ = true;
    return true;
}

void SteamRuntime::shutdown()
{
    if (initialized_ && api_.Shutdown) {
        api_.Shutdown();
    }
    initialized_ = false;
}

} // namespace spacewar_bridge
